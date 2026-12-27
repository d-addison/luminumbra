#include "rendering/FoliageSurface.h"

#include "core/FoliageDirectory.h"
#include "luminumbra_common/core/WaterSeedInputs.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/MarchingCubes.h"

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

static std::optional<FoliageScatterInput> TerrainColumn(const Systems::SHIELD_WorldSystem& world,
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
    return column;
}

// Same centre samples and conservative river remap as the initial mesh. A dry
// resident column supersedes this fallback just as completely as a wet one.
static void
GeneratedWater(const Systems::SHIELD_WorldSystem& world, int side, FoliageScatterInput& column) {
    if (!world.get_params().rivers_enabled && !world.get_params().lakes_enabled) {
        column.water.reset();
        return;
    }
    Chunk seed({column.chunk_xz.x, 0, column.chunk_xz.y});
    HighWaterSeedInputs inputs;
    ComputeWaterSeedInputs(inputs, seed.get_coords(), side, world);
    const auto cells = static_cast<std::size_t>(side * side);
    seed.water_level_data.assign(inputs.rest.begin(), inputs.rest.begin() + side * side);
    seed.water_depth_mm.resize(cells);
    const bool remap =
        world.get_params().rivers_enabled && side != HighWaterSeedInputs::kResolution;
    if (remap)
        ComputeConservativeWaterSeedDepths(seed.water_depth_mm, seed.get_coords(), side, world);
    for (std::size_t i = 0; i < cells; ++i) {
        if (remap) {
            const double bed = std::round(static_cast<double>(inputs.terrain[i]) * 1000);
            seed.water_level_data[i] = static_cast<float>(bed + seed.water_depth_mm[i]) / 1000.f;
        } else {
            const double depth = static_cast<double>(inputs.rest[i] - inputs.terrain[i]) * 1000;
            seed.water_depth_mm[i] =
                static_cast<std::int32_t>(std::clamp(std::round(depth), 0.0, 2147483647.0));
        }
    }
    seed.current_water_resolution.store(side);
    seed.has_water_sim.store(true);
    column.set_water(World::MarchingCubes::CaptureWaterSurface(world, seed));
}

FoliageWaterStamp::Target FoliageWaterStamp::observe(const Systems::SHIELD_WorldSystem& world,
                                                     const Chunk* owner,
                                                     const glm::ivec2& chunk_xz) const {
    // The queried terrain slab may be absent or exactly on a vertical seam.
    if (!owner) {
        world.visit_resident_water(
            chunk_xz.x, chunk_xz.y, [&](const Chunk& layer) { owner = &layer; });
    }
    const Chunk* selected = owner ? &world.column_water_mesh_source(*owner) : nullptr;
    const int side = selected ? selected->current_water_resolution.load() : 0;
    const bool live = selected && selected->get_state() != ChunkState::Loading &&
                      selected->has_water_sim.load() && side > 1 && side <= 32 &&
                      selected->water_level_data.size() >= static_cast<std::size_t>(side * side);
    const bool depth =
        live && selected->water_depth_mm.size() == static_cast<std::size_t>(side * side);
    const int sim = live ? side : world.debug_water_sim_resolution();
    const int next = live ? side : (HighWaterSeedInputs::supports_resolution(sim) ? sim : 16);
    return {.selected = live ? selected : nullptr,
            .geometry_revision = live ? selected->water_geometry_revision() : 0,
            .ring = owner ? owner->water_mesh_ring_version : 0,
            .invalidation = live ? selected->water_mesh_invalidation_version : 0,
            .resolution = next,
            .resident = live,
            .has_depth = depth};
}

bool FoliageWaterStamp::matches(const Target& target) const {
    return resident == target.resident && resolution == target.resolution &&
           revision == target.geometry_revision && ring == target.ring &&
           has_depth == target.has_depth && invalidation == target.invalidation &&
           (!target.resident || source.lock().get() == target.selected);
}

void FoliageWaterStamp::apply(const Systems::SHIELD_WorldSystem& world,
                              const Target& target,
                              FoliageScatterInput& column) {
    if (target.resident) {
        const Chunk* selected = target.selected;
        column.set_water(World::MarchingCubes::CaptureWaterSurface(world, *selected));
        source = world.find_streamed_chunk(selected->get_coords());
    } else {
        GeneratedWater(world, target.resolution, column);
        source.reset();
    }
    resident = target.resident;
    has_depth = target.has_depth;
    resolution = target.resolution;
    revision = target.geometry_revision;
    ring = target.ring;
    invalidation = target.invalidation;
}

bool FoliageWaterStamp::refresh(const Systems::SHIELD_WorldSystem& world,
                                const Chunk* owner,
                                FoliageScatterInput& column) {
    const auto target = observe(world, owner, column.chunk_xz);
    if (matches(target))
        return false;
    apply(world, target, column);
    return true;
}

std::optional<FoliageScatterInput> FoliageScatterColumn(const Systems::SHIELD_WorldSystem& world,
                                                        const glm::ivec3& coords) {
    auto column = TerrainColumn(world, coords);
    if (column)
        FoliageWaterStamp{}.refresh(world, world.find_streamed_chunk(coords).get(), *column);
    return column;
}

const std::vector<FoliageScatterInput>&
FoliageColumnCache::update(const Systems::SHIELD_WorldSystem& world,
                           std::span<Chunk* const> chunks,
                           const Admit& admit,
                           const NeedWater& need_water) {
    ++frame;
    last_complete = false;
    pending.clear();
    pending.reserve(chunks.size());
    for (const auto* chunk : chunks) {
        if (!chunk)
            continue;
        auto it = entries.find(chunk->get_id());
        const bool miss = it == entries.end();
        if (miss) {
            // Keep each finished column, but only publish the ordered visible
            // snapshot once every column in the span has been admitted.
            if (admit && !admit())
                return visible;
            auto column = TerrainColumn(world, chunk->get_coords());
            it = entries.emplace(chunk->get_id(), Entry{std::move(column), {}, frame}).first;
        }
        auto& entry = it->second;
        entry.seen = frame;
        if (!entry.column)
            continue;
        auto& column = *entry.column;
        if (!need_water || need_water(column)) {
            const auto target = entry.water.observe(world, chunk, column.chunk_xz);
            if (!entry.water.matches(target)) {
                if (!miss && admit && !admit())
                    return visible;
                entry.water.apply(world, target, column);
                ++water_rebuild_count;
            }
        }
        pending.push_back(&column);
    }
    std::size_t count = 0;
    for (const auto* column : pending) {
        if (count == visible.size())
            visible.push_back(*column);
        else if (visible[count].chunk_xz != column->chunk_xz ||
                 visible[count].water != column->water)
            visible[count] = *column;
        ++count;
    }
    visible.resize(count);
    if (entries.size() > 4096)
        std::erase_if(entries, [this](const auto& item) { return item.second.seen != frame; });
    last_complete = true;
    return visible;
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
    if (!fctx->masked_by_placement) {
        const auto coords =
            Systems::SHIELD_WorldSystem::world_to_chunk_coords({world_x, h, world_z});
        auto& column = fctx->last_column;
        if (!column || column->chunk_xz != glm::ivec2(coords.x, coords.z)) {
            column.emplace();
            column->chunk_xz = {coords.x, coords.z};
            fctx->water = {};
        }
        fctx->water.refresh(*ws, ws->find_streamed_chunk(coords).get(), *column);
        const float level = column->water ? column->water->at(world_x / CHUNK_SIZE_X - coords.x,
                                                              world_z / CHUNK_SIZE_Z - coords.z)
                                          : SEA_LEVEL;
        if (h <= level + kRootClearance) {
            s.valid = false;
            return s;
        }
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
