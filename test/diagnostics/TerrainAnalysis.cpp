#include "TerrainAnalysis.h"
#include "world/TerrainSpawn.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace Luminumbra::World::Analysis {
namespace {
struct Stats {
    std::vector<float> slopes, residuals;
    std::size_t steep = 0, land = 0, connected = 0, bestIsland = 0;
    double heights = 0;
    void add(const Column& p) {
        if (!std::isfinite(p.height) || !std::isfinite(p.water) || !std::isfinite(p.slope) ||
            !std::isfinite(p.residual))
            throw std::domain_error("non-finite terrain");
        slopes.push_back(p.slope);
        residuals.push_back(p.residual);
        steep += p.slope > kPlayerMaxSlopeDegrees;
        land += p.height > p.water;
        heights += p.height;
    }
    static float percentile(const std::vector<float>& sorted, std::size_t pct) {
        return sorted.empty() ? 0 : sorted[(sorted.size() - 1) * pct / 100];
    }
    nlohmann::json report() {
        std::sort(slopes.begin(), slopes.end());
        std::sort(residuals.begin(), residuals.end());
        const auto n = static_cast<double>(slopes.size());
        return {
            {"area", n / (side * side)},
            {"height_mean", heights / n},
            {"p50", percentile(slopes, 50)},
            {"p90", percentile(slopes, 90)},
            {"p99", percentile(slopes, 99)},
            {"steep", static_cast<double>(steep) / n},
            {"jaggedness", percentile(residuals, 95)},
            {"land", static_cast<double>(land) / n},
            {"water", 1 - static_cast<double>(land) / n},
            {"best_component",
             land ? static_cast<double>(bestIsland) / static_cast<double>(land) : 0},
            {"connected", land ? static_cast<double>(connected) / static_cast<double>(land) : 0}};
    }
};

struct Hash {
    u64 value = 14695981039346656037ull;
    void mix(u64 bits) {
        for (int i = 0; i < 8; ++i) {
            value = (value ^ (bits & 255u)) * 1099511628211ull;
            bits >>= 8;
        }
    }
    void sample(float v) {
        mix(std::bit_cast<u32>(v));
    }
};

u64 ChunkDigest(const Generator& world, IVec3 coords) {
    Chunk chunk(coords);
    world.GenerateChunkData(chunk);
    Hash h;
    for (float v : chunk.heightmap_data)
        h.sample(v);
    for (float v : chunk.sdf_data)
        h.sample(v);
    for (u8 v : chunk.material_data)
        h.mix(v);
    for (int dz = 0; dz <= 16; dz += 4)
        for (int dx = 0; dx <= 16; dx += 4) {
            const float x = static_cast<float>(16 * coords.x + dx),
                        z = static_cast<float>(16 * coords.z + dz);
            const float y = world.GetTerrainHeightAt(x, z);
            h.sample(y);
            h.mix(world.BiomeIdAt(x, z));
            h.mix(static_cast<u8>(world.SurfaceVertexMaterial(x, z, y)));
            h.sample(world.WaterLevelAt(x, z));
        }
    return h.value;
}
} // namespace

std::string Digest(const Generator& world, unsigned workers, bool reverse) {
    // One contiguous region crossing both axes, plus deep SDF and remote biome samples.
    constexpr std::array<IVec3, 8> coords{{{-1, 0, -1},
                                           {-1, 0, 0},
                                           {0, 0, -1},
                                           {0, 0, 0},
                                           {0, -3, 0},
                                           {17, 1, -21},
                                           {-29, 0, 12},
                                           {37, 0, 23}}};
    std::array<u64, coords.size()> slots{};
    if (!workers)
        throw std::invalid_argument("zero workers");
    auto generate = [&](unsigned start) {
        for (std::size_t i = start; i < coords.size(); i += workers) {
            const auto j = reverse ? coords.size() - 1 - i : i;
            slots[j] = ChunkDigest(world, coords[j]);
        }
    };
    {
        std::vector<std::jthread> jobs;
        for (unsigned k = 1; k < workers; ++k)
            jobs.emplace_back(generate, k);
        generate(0);
    }
    Hash h;
    for (auto v : slots)
        h.mix(v);
    for (const auto& pool : world.structure_pools()) {
        for (const auto& site : SitesInArea(pool, world.get_seed(), -256, -256, 256, 256)) {
            h.mix(site.site_seed);
            h.mix(ComputeAssembledVoxelHash(world.AssembleSite(pool, site)));
        }
    }
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << h.value;
    return out.str();
}

Region Sample(const Generator& world) {
    Region grid;
    grid.reserve(side * side);
    for (std::size_t i = 0; i < side * side; ++i) {
        const float x = (static_cast<float>(i % side) - static_cast<float>(side / 2)) * pitch;
        const float z = (static_cast<float>(i / side) - static_cast<float>(side / 2)) * pitch;
        const float h = world.GetTerrainHeightAt(x, z);
        const float l = world.GetTerrainHeightAt(x - 1, z), r = world.GetTerrainHeightAt(x + 1, z);
        const float b = world.GetTerrainHeightAt(x, z - 1), f = world.GetTerrainHeightAt(x, z + 1);
        const float residual = std::max(std::abs(h - (l + r) * 0.5f), std::abs(h - (b + f) * 0.5f));
        const auto water = world.GeneratedWaterAt(x, z);
        grid.push_back({.height = h,
                        .slope = TerrainSlopeDegrees(h, l, r, b, f),
                        .residual = residual,
                        .water = water.level,
                        .biome = world.BiomeIdAt(x, z),
                        .water_source = water.source,
                        .downhill = {l - r, b - f}});
    }
    return grid;
}

nlohmann::json Measure(const Region& grid, const Generator& world) {
    if (grid.size() != side * side)
        throw std::invalid_argument("unexpected grid size");
    Stats all;
    std::map<u8, Stats> byBiome;
    std::vector<float> crossings;
    std::vector<bool> available(grid.size());
    for (std::size_t i = 0; i < grid.size(); ++i) {
        const auto& p = grid[i];
        all.add(p);
        byBiome[p.biome].add(p);
        available[i] = p.height > p.water && p.slope <= kPlayerMaxSlopeDegrees;
        auto cross = [&](std::size_t j) {
            if (grid[j].biome != p.biome)
                crossings.push_back(std::abs(grid[j].height - p.height) / pitch);
        };
        if (i % side)
            cross(i - 1);
        if (i >= side)
            cross(i - side);
    }
    std::vector<std::size_t> largest;
    for (std::size_t i = 0; i < grid.size(); ++i) {
        if (!available[i])
            continue;
        std::vector<std::size_t> queue{i};
        available[i] = false;
        for (std::size_t head = 0; head < queue.size(); ++head) {
            auto visit = [&](std::size_t j) {
                if (available[j]) {
                    available[j] = false;
                    queue.push_back(j);
                }
            };
            const auto k = queue[head];
            if (k % side)
                visit(k - 1);
            if (k % side + 1 < side)
                visit(k + 1);
            if (k >= side)
                visit(k - side);
            if (k + side < grid.size())
                visit(k + side);
        }
        std::map<u8, std::size_t> counts;
        for (auto k : queue)
            ++counts[grid[k].biome];
        for (auto [id, count] : counts)
            byBiome[id].bestIsland = std::max(byBiome[id].bestIsland, count);
        if (queue.size() > largest.size())
            largest = std::move(queue);
    }
    all.bestIsland = all.connected = largest.size();
    for (auto i : largest)
        ++byBiome[grid[i].biome].connected;
    auto report = all.report();
    double dominance = 0;
    for (auto& [id, stats] : byBiome) {
        auto biome = stats.report();
        dominance = std::max(dominance, biome.at("area").get<double>());
        report["biomes"][world.biome_table().name_for(id)] = biome;
    }
    report["dominance"] = dominance;
    report["count"] = byBiome.size() - byBiome.count(kNoBiome);
    std::sort(crossings.begin(), crossings.end());
    report["boundary_p95"] = Stats::percentile(crossings, 95);
    const auto spawn = TerrainSpawn(world);
    report["spawn"] = {spawn.x, spawn.y, spawn.z};
    report["viable"] = ViableSpawn(world, spawn.x, spawn.z);
    return report;
}
} // namespace Luminumbra::World::Analysis
