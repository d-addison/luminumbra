#include "LandLookWorld.h"

#include "world/TerrainSpawn.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

namespace Luminumbra::World::Look {
namespace {

constexpr float kFarStart = 1536.0f;

// The first viable ground on square rings around a point, in the order TerrainSpawn walks them.
std::optional<Vec2> ViableNear(const Generator& world, Vec2 around) {
    for (int r = 0; r <= 64; ++r) {
        for (int j = -r; j <= r; ++j) {
            for (int i = -r; i <= r; ++i) {
                if (std::max(std::abs(i), std::abs(j)) != r)
                    continue;
                const float x = around.x + 16.0f * static_cast<float>(i);
                const float z = around.y + 16.0f * static_cast<float>(j);
                if (ViableSpawn(world, x, z))
                    return Vec2{x, z};
            }
        }
    }
    return std::nullopt;
}

Wet Kind(Generator::WaterSource source) {
    switch (source) {
        case Generator::WaterSource::Lake:
            return Wet::Lake;
        case Generator::WaterSource::River:
            return Wet::River;
        default:
            return Wet::Sea;
    }
}

} // namespace

std::vector<Vec2> Starts(const Generator& world) {
    const Vec3 spawn = TerrainSpawn(world);
    std::vector<Vec2> starts{{spawn.x, spawn.z}};
    for (const Vec2 step :
         {Vec2{kFarStart, 0}, Vec2{-kFarStart, 0}, Vec2{0, kFarStart}, Vec2{0, -kFarStart}}) {
        if (const auto far_start = ViableNear(world, {8.0f + step.x, 8.0f + step.y}))
            starts.push_back(*far_start);
    }
    return starts;
}

Grid SampleWindow(const Generator& world, Vec2 start) {
    Grid grid;
    grid.pitch = static_cast<float>(kPitchM);
    grid.probe_m = static_cast<float>(kProbeM);
    grid.side = 2 * kHalfExtentM / kPitchM + 1;
    grid.start_x = grid.start_z = grid.side / 2;
    grid.origin_x = start.x - static_cast<float>(kHalfExtentM);
    grid.origin_z = start.y - static_cast<float>(kHalfExtentM);
    grid.cells.resize(static_cast<std::size_t>(grid.side) * static_cast<std::size_t>(grid.side));
    for (int z = 0; z < grid.side; ++z) {
        for (int x = 0; x < grid.side; ++x) {
            const float wx = grid.world_x(x), wz = grid.world_z(z);
            const float h = world.GetTerrainHeightAt(wx, wz);
            const float l = world.GetTerrainHeightAt(wx - 1, wz),
                        r = world.GetTerrainHeightAt(wx + 1, wz);
            const float b = world.GetTerrainHeightAt(wx, wz - 1),
                        f = world.GetTerrainHeightAt(wx, wz + 1);
            const auto water = world.GeneratedWaterAt(wx, wz);
            Cell cell;
            cell.height = h;
            cell.slope = TerrainSlopeDegrees(h, l, r, b, f);
            cell.level = water.level;
            // Wet where the generated water stands over the ground, as in Analysis::Sample.
            cell.wet = h > water.level ? Wet::None : Kind(water.source);
            grid.at(x, z) = cell;
        }
    }
    // The straight edge between two dry cells, probed every kProbeM metres. A river narrower than
    // a cell lies between the centres and no cell shows it; a riser, wall or gorge narrower than
    // a cell leaves both cell faces gentle. The heights of the probes give the largest step
    // between two of them, and the same heights say where the water is looked for (every
    // kWaterProbeM metres, as the body's lattice is finer than the water needs). A river or
    // gorge narrower than the probe spacing can still be missed.
    struct Edge {
        bool wet = false;
        float step = 0;
    };
    constexpr int kProbes = kPitchM / kProbeM;
    const auto probe = [&](int x0, int z0, int x1, int z1) {
        Edge edge;
        const float ax = grid.world_x(x0), az = grid.world_z(z0);
        const float dx = grid.world_x(x1) - ax, dz = grid.world_z(z1) - az;
        float before = grid.at(x0, z0).height;
        for (int i = 1; i <= kProbes; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kProbes);
            const bool last = i == kProbes;
            const float wx = ax + dx * t, wz = az + dz * t;
            const float h = last ? grid.at(x1, z1).height : world.GetTerrainHeightAt(wx, wz);
            edge.step = std::max(edge.step, std::abs(h - before));
            before = h;
            if (!last && !edge.wet && (i * kProbeM) % kWaterProbeM == 0)
                edge.wet = h <= world.GeneratedWaterAt(wx, wz).level;
        }
        return edge;
    };
    for (int z = 0; z < grid.side; ++z) {
        for (int x = 0; x < grid.side; ++x) {
            auto& cell = grid.at(x, z);
            if (cell.wet != Wet::None)
                continue;
            if (x + 1 < grid.side && grid.at(x + 1, z).wet == Wet::None) {
                const Edge edge = probe(x, z, x + 1, z);
                cell.water_east = edge.wet;
                cell.step_east = edge.step;
            }
            if (z + 1 < grid.side && grid.at(x, z + 1).wet == Wet::None) {
                const Edge edge = probe(x, z, x, z + 1);
                cell.water_south = edge.wet;
                cell.step_south = edge.step;
            }
        }
    }
    return grid;
}

std::vector<nlohmann::json> Rows(const Generator& world, const Params& params) {
    std::vector<nlohmann::json> rows;
    int index = 0;
    for (const Vec2 start : Starts(world)) {
        auto row = Measure(SampleWindow(world, start), params);
        row["start_kind"] = index == 0 ? "spawn" : "far";
        row["start_index"] = index++;
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<nlohmann::json> PresetRows(const std::filesystem::path& preset_file,
                                       const std::vector<int>& seeds,
                                       const Params& params,
                                       unsigned workers) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    const auto preset = world::LoadTerrainPreset(preset_file, root / "data");
    if (!preset.ok)
        throw std::runtime_error("cannot load " + preset_file.string());
    std::vector<std::vector<nlohmann::json>> by_seed(seeds.size());
    std::atomic<std::size_t> next = 0;
    std::exception_ptr failure;
    std::mutex lock;
    const auto work = [&] {
        try {
            for (auto i = next++; i < seeds.size(); i = next++) {
                Generator world(nullptr, nullptr, preset.params, seeds[i]);
                by_seed[i] = Rows(world, params);
                for (auto& row : by_seed[i]) {
                    row["preset"] = preset_file.stem().string();
                    row["seed"] = seeds[i];
                }
            }
        } catch (...) {
            const std::scoped_lock hold(lock);
            failure = std::current_exception();
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 1; i < std::max(1u, workers); ++i)
        threads.emplace_back(work);
    work();
    for (auto& thread : threads)
        thread.join();
    if (failure)
        std::rethrow_exception(failure);
    std::vector<nlohmann::json> rows;
    for (auto& part : by_seed)
        rows.insert(rows.end(), part.begin(), part.end());
    return rows;
}

} // namespace Luminumbra::World::Look
