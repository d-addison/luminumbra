#include "ImpostorBake.h"
#include "ImpostorBakePath.h"
#include "core/Log.h"
#include "rhi/AtlasBake.h"
#include "rhi/DebugGroups.h"

#include "Canopy.h"
#include "Mesh.h"
#include "RenderPipeline.h"
#include "TreeAtlasBake.h"
#include "TreeLod.h"
#include "kit/KitTexture.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <fstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

TreeBakeMaterials TreeMaterials(const RenderPipeline& rp) {
    TreeBakeMaterials result{rp.static_model_texture_array(),
                             rp.static_model_normal_array(),
                             rp.static_model_surface_array()};
    for (std::size_t i = 0; i < result.parts.size(); ++i)
        if (const auto* texture = rp.static_model_tex(Canopy::Key(i)))
            result.parts[i] = *texture;
    result.images = rp.static_model_images();
    return result;
}

namespace {
constexpr std::array<unsigned char, 3> kPreviewBackground{255, 0, 255}; // Diagnostic export only.

bool WritePpm(const std::string& path, int w, int h, const std::vector<unsigned char>& rgb) {
    std::ofstream f(path, std::ios::binary);
    if (!f)
        return false;
    f << "P6\n" << w << ' ' << h << "\n255\n";
    f.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    f.close();
    return !f.fail();
}

struct RenderedAtlas {
    bool ok = false;
    Rhi::BakedAtlas textures;
    int size = 0;
    glm::vec3 center{0.0f};
    float radius = 0;
    std::string err;
    ImpostorCoverage alpha_coverage;
    std::vector<unsigned char> rgba;
};
RenderedAtlas RenderAtlas(const std::string& rootDir,
                          const TreeBakeMaterials& materials,
                          const OctaImpostorGrid& grid,
                          const Canopy* tree = nullptr,
                          std::size_t level = 0) {
    RenderedAtlas out;
    const int n = grid.gridResolution;
    const int tile = grid.tileResolution;
    if (n <= 0 || n > kImpostorMaxGrid || tile <= 0 || tile > kImpostorMaxAtlasSide / n) {
        out.err = "invalid impostor atlas dimensions";
        return out;
    }
    const int atlas = n * tile;
    const auto bytes = ImpostorRgbaBytes(atlas, atlas, n);
    // At most 8192^2 RGBA8 texels (256 MiB), shared by validation and export.
    out.rgba.resize(bytes);
    out.size = atlas;

    std::array<std::unique_ptr<MeshPayload>, Canopy::roles.size()> loaded;
    std::array<Rhi::AtlasPart, Canopy::roles.size()> parts{};
    glm::vec3 unionC(0.0f);
    float unionR = 0.0f;
    bool first = true;
    for (std::size_t role = 0; role < Canopy::roles.size(); ++role) {
        const auto key = Canopy::Key(role);
        if (tree && !tree->has(role)) {
            parts[role].absent = true;
            continue;
        }
        const auto full = rootDir.empty() ? key : rootDir + "/" + key;
        if (!tree) {
            loaded[role] = MeshLoader::Read(ImpostorBakeMeshPath(full), true);
            // Legacy packs provide only LOD0..2. Keep their full-detail bake.
            if (!loaded[role])
                loaded[role] = MeshLoader::Read(full);
        }
        const auto* m = tree ? &tree->meshes[level][role] : loaded[role].get();
        if (!m || m->indices.empty() || m->vertices.empty() || m->jointCount ||
            !m->skinnedVertices.empty()) {
            out.err = std::string("failed to load tree part: ") + full;
            return out;
        }
        const glm::vec3 c(m->boundingSphere.x, m->boundingSphere.y, m->boundingSphere.z);
        const float r = m->boundingSphere.w;
        if (first) {
            unionC = c;
            unionR = r;
            first = false;
        } else {
            const glm::vec3 mid = (unionC + c) * 0.5f;
            unionR = glm::max(glm::length(mid - unionC) + unionR, glm::length(mid - c) + r);
            unionC = mid;
        }
        const auto* tex = &materials.parts[role];
        if (tex->albedoLayer < 0 || tex->normalLayer < 0) {
            out.err = std::string("required tree material is unavailable: ") + key;
            return out;
        }
        parts[role] = {m->vertices,
                       m->indices,
                       tex->albedoLayer,
                       tex->normalLayer,
                       tex->alphaTest,
                       tex->doubleSided,
                       false,
                       {},
                       tex->leafLight.a};
    }
    if (tree) {
        unionR = tree->radius;
        unionC = tree->center;
    }
    if (unionR <= 0.0f)
        unionR = 1.0f;
    out.center = unionC;
    out.radius = unionR;

    std::array<glm::mat4, kImpostorMaxGrid * kImpostorMaxGrid> views;
    std::size_t count = 0;
    const float D = unionR * 2.0f;
    const float hr = unionR; // Match the runtime quad half-size; retain the complete silhouette.
    for (int j = 0; j < n; ++j) {
        for (int i = 0; i < n; ++i) {
            const Vec3f d3 = OctaTileDirection(i, j, grid);
            glm::vec3 dir(d3.x, d3.y, d3.z);
            const glm::vec3 eye = unionC + dir * D;
            const auto basis = OctaTileUp(d3);
            const glm::vec3 up(basis.x, basis.y, basis.z);
            views[count++] = glm::orthoRH_ZO(-hr, hr, -hr, hr, D + unionR * 2.0f, 0.01f) *
                             glm::lookAt(eye, unionC, up);
        }
    }

    RenderResourceRegistry resources;
    bool leafLight = false;
    for (std::size_t role = 0; role < parts.size(); ++role) {
        if (parts[role].absent)
            continue;
        parts[role].maps = Rhi::atlas_page(resources, role, materials.parts[role]);
        leafLight |= parts[role].transmitted_light > 0;
    }
    const Rhi::AtlasBake command{resources,
                                 Rhi::atlas_inputs(resources, materials),
                                 parts,
                                 n,
                                 tile,
                                 std::span(views).first(count),
                                 out.rgba,
                                 leafLight};
    out.textures = Rhi::current_device().graphics().bake_atlas(command, out.err);
    if (!out.textures)
        return out;
    out.alpha_coverage = MeasureImpostorCoverage(out.rgba, atlas, atlas, n);
    out.ok = out.alpha_coverage.usable();
    if (!out.ok) {
        out.err = std::string("atlas alpha coverage refused: ") + out.alpha_coverage.status();
        LUMINUMBRA_CORE_ERROR(
            "Tree impostor atlas {} refused: alpha coverage {:.6f} ({}); using mesh LODs",
            TreeImpostorAtlasName(),
            out.alpha_coverage.coverage,
            out.alpha_coverage.status());
        out.textures = {};
    }
    return out;
}

} // namespace

TreeAtlasBake BakeRuntimeTreeAtlas(const std::string& root,
                                   const TreeBakeMaterials& materials,
                                   TreeAtlasTier tier,
                                   const Canopy* tree) {
    Rhi::ScopedDebugGroup group("impostor_bake");
    TreeAtlasBake result;
    auto atlas = RenderAtlas(root, materials, tier.grid, tree);
    result.coverage = atlas.alpha_coverage;
    if (!atlas.ok) {
        result.error = atlas.err;
        return result;
    }
    result.grid = tier.grid.gridResolution;
    result.center = {atlas.center.x, atlas.center.y, atlas.center.z};
    result.radius = atlas.radius;
    const auto width = static_cast<unsigned>(atlas.size);
    result.albedo = Kit::EncodeAtlas(atlas.rgba, width, tier.side);
    std::vector<std::uint8_t> coverage(tier.side * tier.side);
    for (unsigned y = 0; y < width; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            coverage[y * tier.side + x] = atlas.rgba[4 * (y * width + x) + 3];
        }
    }
    if (!atlas.textures.read_normal_rgb(atlas.rgba, true))
        throw std::runtime_error("failed to read impostor surface");
    result.normal = Kit::EncodeAtlas(atlas.rgba, width, tier.side, std::move(coverage));
    return result;
}

ImpostorBakeResult BakeTreeImpostorAtlas(const std::string& outPpmPath,
                                         const std::string& rootDir,
                                         const RenderPipeline& rp,
                                         const OctaImpostorGrid& grid) {
    Rhi::ScopedDebugGroup group("impostor_bake");
    ImpostorBakeResult out;
    RenderedAtlas ra = RenderAtlas(rootDir, TreeMaterials(rp), grid, rp.canopy());
    out.atlas_size = ra.size;
    if (!ra.ok) {
        out.error = ra.err;
        return out;
    }

    const bool padded = grid.gridResolution == kLargeTreeAtlas.grid.gridResolution &&
                        grid.tileResolution == kLargeTreeAtlas.grid.tileResolution;
    const int atlas = padded ? static_cast<int>(kLargeTreeAtlas.side) : ra.size;
    out.atlas_size = atlas;
    const int n = std::max(1, grid.gridResolution);
    const int tile = std::max(1, grid.tileResolution);
    const auto& rgba = ra.rgba;
    const auto pixels = static_cast<std::size_t>(atlas) * static_cast<std::size_t>(atlas);
    // Export buffers share the validated atlas bound: at most 8192^2 RGB texels each.
    std::vector<unsigned char> rgb(pixels * 3u);
    std::vector<unsigned char> nrm(pixels * 3u);
    const auto sourcePixels = rgba.size() / 4u;
    if (!ra.textures.read_normal_rgb(std::span(nrm).first(sourcePixels * 3))) {
        out.error = "failed to read atlas normals";
        return out;
    }
    // Expand backwards so the diagnostic normal image can be padded in place.
    const auto width = static_cast<std::size_t>(ra.size);
    const auto stride = static_cast<std::size_t>(atlas);
    for (std::size_t pixel = pixels; pixel-- > 0;) {
        const auto x = pixel % stride, y = pixel / stride;
        const bool inside = x < width && y < width;
        const auto src = y * width + x;
        for (std::size_t channel = 0; channel < 3; ++channel) {
            rgb[pixel * 3 + channel] = inside && rgba[src * 4 + 3] >= 128
                                           ? rgba[src * 4 + channel]
                                           : kPreviewBackground[channel];
            nrm[pixel * 3 + channel] = inside ? nrm[src * 3 + channel] : 0;
        }
    }
    out.min_coverage = static_cast<float>(ra.alpha_coverage.min_cell);
    out.mean_coverage = static_cast<float>(ra.alpha_coverage.coverage);

    const std::string normalPath = ImpostorNormalAtlasPath(outPpmPath).string();
    const bool normal_written = WritePpm(normalPath, atlas, atlas, nrm);
    out.ok = WritePpm(outPpmPath, atlas, atlas, rgb) && normal_written;
    if (!out.ok)
        out.error = "failed to write atlas PPM: " + outPpmPath;
    else {
        std::ofstream jf(outPpmPath + ".json");
        if (jf) {
            jf << "{\n  \"atlas_size\": " << atlas << ",\n  \"grid\": " << n
               << ",\n  \"tile\": " << tile << ",\n  \"mean_coverage\": " << out.mean_coverage
               << ",\n  \"min_coverage\": " << out.min_coverage << ",\n  \"tile_coverage\": [";
            for (std::size_t k = 0; k < ra.alpha_coverage.cell_count; ++k) {
                if (k)
                    jf << ", ";
                jf << ra.alpha_coverage.cells[k];
            }
            jf << "]\n}\n";
            jf.close();
        }
        if (!jf) {
            out.ok = false;
            out.error = "failed to write atlas coverage JSON: " + outPpmPath;
        }
    }
    return out;
}

ImpostorAtlasTextures BakeTreeImpostorAtlasToTextures(const std::string& rootDir,
                                                      const RenderPipeline& rp,
                                                      const OctaImpostorGrid& grid) {
    Rhi::ScopedDebugGroup group("impostor_bake");
    ImpostorAtlasTextures out;
    RenderedAtlas ra = RenderAtlas(rootDir, TreeMaterials(rp), grid, rp.canopy());
    out.alpha_coverage = ra.alpha_coverage;
    if (!ra.ok) {
        out.error = ra.err;
        return out;
    }
    out.ok = true;
    ra.textures.release_to(out);
    out.grid = std::max(1, grid.gridResolution);
    out.center = {ra.center.x, ra.center.y, ra.center.z};
    out.radius = ra.radius;
    return out;
}

ImpostorAtlasTextures BakeCanopyAtlas(const Canopy& tree, const TreeBakeMaterials& materials) {
    ImpostorAtlasTextures out;
    const auto& [albedo, normal, surface] = materials.images;
    if ((!materials.albedo || !materials.normal || !materials.surface) &&
        (!albedo || !normal || !surface)) {
        out.error = "missing canopy materials";
        return out;
    }
    // Check coarser meshes first, retaining the full-detail reference bake
    // for diagnostics. Runtime views use the selected hardware grid.
    double worst = 1;
    std::array<std::vector<std::uint8_t>, 3> masks;
    const auto alpha_of = [](const std::vector<unsigned char>& rgba) {
        std::vector<std::uint8_t> alpha(rgba.size() / 4);
        for (std::size_t i = 0; i < alpha.size(); ++i)
            alpha[i] = rgba[i * 4 + 3];
        return alpha;
    };
    // Without a producer's views, the coarser levels answer to the full-detail mesh.
    std::vector<std::uint8_t> own;
    if (tree.reference.empty()) {
        const auto atlas = RenderAtlas({}, materials, tree.grid, &tree);
        out.alpha_coverage = atlas.alpha_coverage;
        if (!atlas.ok) {
            out.error = atlas.err;
            return out;
        }
        own = alpha_of(atlas.rgba);
    }
    const std::span<const std::uint8_t> reference = own.empty() ? tree.reference : own;
    for (std::size_t level : {2u, 1u, 0u}) {
        auto atlas = RenderAtlas({}, materials, tree.grid, &tree, level);
        out.alpha_coverage = atlas.alpha_coverage;
        if (!atlas.ok) {
            out.error = atlas.err;
            return out;
        }
        try {
            worst = std::min(worst, tree.CheckViews(atlas.rgba, level, reference));
            auto& mask = masks[level];
            mask = alpha_of(atlas.rgba);
            if (level < 2)
                out.max_switch_pixels = std::max(
                    out.max_switch_pixels, tree.CheckSwitch(mask, masks[level + 1], level + 1));
            if (level == 0)
                out.max_switch_pixels =
                    std::max(out.max_switch_pixels, tree.CheckSwitch(masks[2], mask, 3));
        } catch (const std::invalid_argument& e) {
            out.error = e.what();
        }
        if (!out.error.empty())
            return out;
        if (level != 0)
            continue;
        out.ok = true;
        out.min_iou = worst;
        atlas.textures.release_to(out);
        out.grid = tree.grid.gridResolution;
        out.center = {tree.center.x, tree.center.y, tree.center.z};
        out.radius = tree.radius;
    }
    return out;
}

} // namespace Luminumbra::Rendering
