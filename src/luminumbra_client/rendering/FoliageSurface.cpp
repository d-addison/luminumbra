#include "rendering/FoliageSurface.h"

#include "core/FoliageDirectory.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Rendering {

bool LoadWorldFoliage(FoliagePass& pass,
                      const std::filesystem::path& data_root,
                      const Systems::SHIELD_WorldSystem& world,
                      std::optional<glm::vec2> spawn) {
    return LoadWorldFoliage(pass, data_root, world, spawn, nullptr);
}

bool LoadWorldFoliage(FoliagePass& pass,
                      const std::filesystem::path& data_root,
                      const Systems::SHIELD_WorldSystem& world,
                      std::optional<glm::vec2> spawn,
                      const Client::App::WorldContentKit* kit) {
    const auto directory = Client::ResolveFoliageDirectory(data_root.parent_path());
    // The standalone palette of a world without biomes has no parts for a kit to supply.
    return pass.load_scatter_set(directory / "scatter_set.json",
                                 world.biomes_enabled() ? &world.biome_table() : nullptr,
                                 world.get_seed(),
                                 spawn,
                                 world.biomes_enabled() ? kit : nullptr,
                                 nullptr,
                                 data_root / "common/atlas_content.json");
}

std::optional<FoliageScatterInput> FoliageScatterColumn(const Systems::SHIELD_WorldSystem& world,
                                                        const glm::ivec3& coords) {
    static_assert(CHUNK_SIZE_X == CHUNK_SIZE_Z);
    FoliageScatterInput column;
    column.chunk_xz = {coords.x, coords.z};
    column.extent_m = static_cast<float>(CHUNK_SIZE_X);
    column.origin = {static_cast<float>(coords.x * CHUNK_SIZE_X),
                     0,
                     static_cast<float>(coords.z * CHUNK_SIZE_Z)};
    const float center_x = column.origin.x + .5f * column.extent_m;
    const float center_z = column.origin.z + .5f * column.extent_m;
    const float height = world.GetTerrainHeightAt(center_x, center_z);
    const float bottom = static_cast<float>(coords.y * CHUNK_SIZE_Y);
    // Ground exactly on a chunk border is the top face of the chunk below, which holds its mesh.
    if (height <= bottom || height > bottom + CHUNK_SIZE_Y)
        return std::nullopt;
    column.biome_id = world.BiomeIdAt(center_x, center_z);
    if (world.biomes_enabled() && world.biome_table().blend_width_m() > 0) {
        column.sample_climate(world.biome_table(),
                              [&](float x, float z) { return world.BiomeClimateAt(x, z); });
    } else if (world.biomes_enabled()) {
        column.sample_density([&](float x, float z) {
            return world.biome_table().vegetation_for(world.BiomeIdAt(x, z)).density;
        });
    } else {
        column.density = .3f;
    }
    const auto& params = world.get_params();
    if (params.rivers_enabled || params.lakes_enabled) {
        column.sample_water([&](float x, float z) { return world.WaterLevelAt(x, z); },
                            world.debug_water_sim_resolution());
    }
    return column;
}

FoliagePass::SurfaceSample FoliageSurfaceQuery(void* ctx, float world_x, float world_z) {
    FoliagePass::SurfaceSample s;
    auto* fctx = static_cast<FoliageScatterContext*>(ctx);
    if (fctx == nullptr || fctx->world_system == nullptr) {
        s.valid = false;
        return s;
    }
    Luminumbra::Systems::SHIELD_WorldSystem* ws = fctx->world_system;
    const float h = ws->GetTerrainHeightAt(world_x, world_z);
    s.height = h;
    if (h <= ws->WaterLevelAt(world_x, world_z) + FoliageWaterGrid::clearance) {
        s.valid = false;
        return s;
    }
    // ROOFED-CAVE REJECT (cave bug A): GetTerrainHeightAt is the ANALYTIC heightmap
    // surface and ignores the cave SDF. Where a cavern roof rises above that surface,
    // the heightmap point sits INSIDE a roofed air pocket, so grass cards were being
    // planted on ledges deep in cave chambers (green albedo patches underground). Only
    // OPEN-SKY columns should grow ground cover: probe straight up from the surface and
    // reject if SOLID terrain lies within a short overhead span. DENSITY CONVENTION
    // ( root cause — this probe shipped INVERTED and rejected every open-sky
    // column, defoliating the world): worldgen density = (y - height) + cave carve, so
    // SOLID = density < 0 and air = >= 0 (the mesher's solid corner is val < iso 0).
    // Pure read of the deterministic SDF — render-only, never hashed.
    {
        constexpr float kRoofProbeM = 6.0f; // solid this far overhead == roofed
        constexpr float kRoofStep = 1.0f;
        for (float up = kRoofStep; up <= kRoofProbeM; up += kRoofStep) {
            if (ws->get_density_at(Luminumbra::Vec3(world_x, h + up, world_z)) < 0.0f) {
                s.valid = false; // a roof overhead -> underground, no sky-lit grass
                return s;
            }
        }
    }
    // Slope from a 1 m central finite difference of the shaped height (pure).
    const float hx = ws->GetTerrainHeightAt(world_x + 1.0f, world_z);
    const float hz = ws->GetTerrainHeightAt(world_x, world_z + 1.0f);
    const float grad = std::sqrt((hx - h) * (hx - h) + (hz - h) * (hz - h));
    s.slope = std::clamp(grad, 0.0f, 1.0f); // 1 m rise over 1 m == slope 1
    // Moisture proxy: the biome density already encodes it; modulate mildly by a
    // height-band proxy (lower/flatter ground reads wetter). Render-only.
    s.moisture = std::clamp(1.0f - s.slope, 0.0f, 1.0f);
    s.valid = true;
    return s;
}

} // namespace Luminumbra::Rendering
