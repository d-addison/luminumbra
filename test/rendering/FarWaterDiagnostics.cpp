#include "FarWaterDiagnostics.h"

#include "luminumbra_client/rendering/FarLodSystem.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Rendering::WaterAudit {
namespace {

Patch Grid(Point origin, std::int64_t step, std::size_t side) {
    Patch patch{origin, step, side, {}, {}};
    patch.samples.resize(side * side);
    patch.cells.resize((side - 1) * (side - 1));
    return patch;
}

// The terrain triangles of both builders stay inside individual grid cells. At a
// grid corner a triangle can therefore cover the point only with a vertex there.
// Take the highest indexed crossing, ignoring skirts and lower cave surfaces.
template<class Position>
bool ReadGround(Patch& patch,
                std::span<const std::uint32_t> indices,
                std::size_t vertex_count,
                const Position& position) {
    if (indices.size() % 3 != 0) {
        return false;
    }
    const auto step = static_cast<double>(patch.step);
    for (const auto index : indices) {
        if (index >= vertex_count) {
            return false;
        }
        const auto p = position(index);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
            return false;
        }
        const double x = p.x / step, z = p.z / step;
        const auto side = static_cast<double>(patch.side);
        if (x < 0 || z < 0 || x >= side || z >= side || x != std::floor(x) || z != std::floor(z)) {
            continue;
        }
        const auto node = static_cast<std::size_t>(z) * patch.side + static_cast<std::size_t>(x);
        auto& top = patch.samples[node].ground;
        if (!top || p.y > *top) {
            top = p.y;
        }
    }
    return true;
}

// Mesh cache optimisation can separate the two triangles of a cell.
template<class Position>
bool ReadSheet(Patch& patch,
               std::span<const std::uint32_t> indices,
               std::size_t vertex_count,
               const Position& position) {
    if (indices.size() % 3 != 0) {
        return false;
    }
    const auto step = static_cast<double>(patch.step);
    while (!indices.empty()) {
        std::array<glm::dvec3, 3> triangle{};
        auto x = patch.side, z = patch.side;
        for (std::size_t i = 0; i < triangle.size(); ++i) {
            if (indices[i] >= vertex_count) {
                return false;
            }
            auto& p = triangle[i];
            p = position(indices[i]);
            p.x /= step;
            p.z /= step;
            const auto side = static_cast<double>(patch.side);
            if (!(p.x >= 0 && p.x < side && p.z >= 0 && p.z < side && std::isfinite(p.y)) ||
                p.x != std::floor(p.x) || p.z != std::floor(p.z)) {
                return false;
            }
            x = std::min(x, static_cast<std::size_t>(p.x));
            z = std::min(z, static_cast<std::size_t>(p.z));
        }
        if (x + 1 >= patch.side || z + 1 >= patch.side) {
            return false;
        }
        auto& cell = patch.cells[z * (patch.side - 1) + x];
        unsigned mask = 0;
        for (const auto& p : triangle) {
            const auto dx = static_cast<std::size_t>(p.x) - x;
            const auto dz = static_cast<std::size_t>(p.z) - z;
            if (dx > 1 || dz > 1) {
                return false;
            }
            const auto corner = dx + 2 * dz;
            const unsigned bit = 1u << corner;
            if ((mask & bit) != 0 || ((cell.corners & bit) != 0 && cell.water[corner] != p.y)) {
                return false;
            }
            mask |= bit;
            cell.water[corner] = p.y;
        }
        // A complete quad consists of two triangles sharing either diagonal.
        const auto shared = cell.corners & mask;
        if (cell.corners != 0 && shared != 0b0110 && shared != 0b1001) {
            return false;
        }
        cell.corners |= mask;
        indices = indices.subspan(3);
    }
    return std::ranges::all_of(
        patch.cells, [](const Cell& cell) { return cell.corners == 0 || cell.corners == 15; });
}

struct Location {
    const Patch& patch;
    std::size_t x, z;

    const Cell& cell() const {
        return patch.cells[z * (patch.side - 1) + x];
    }
    const Sample& sample(std::size_t corner) const {
        return patch.samples[(z + corner / 2) * patch.side + x + corner % 2];
    }
    bool shoreline() const {
        if (cell().corners == 0) {
            return false;
        }
        const bool wet = sample(0).wet;
        return sample(1).wet != wet || sample(2).wet != wet || sample(3).wet != wet;
    }
    Point point(std::size_t corner = 0) const {
        return {patch.origin.x + static_cast<std::int64_t>(x + corner % 2) * patch.step,
                patch.origin.z + static_cast<std::int64_t>(z + corner / 2) * patch.step};
    }
};

void CheckCell(const Location& here, Report& result) {
    const auto& cell = here.cell();
    if (cell.corners == 0) {
        return;
    }
    ++result.emitted;
    const bool shore = here.shoreline();
    if (shore) {
        ++result.shore;
    }
    Difference exposed{}, buried{}, observed{};
    for (std::size_t i = 0; i < cell.water.size(); ++i) {
        const auto& sample = here.sample(i);
        if (!sample.ground) {
            ++result.missing_ground;
            continue;
        }
        const auto record = [&](Difference& worst, double delta) {
            if (delta > worst.meters) {
                worst = {here.point(), here.point(i), delta, shore};
            }
        };
        if (sample.wet) {
            record(buried, *sample.ground - cell.water[i]);
        } else {
            record(exposed, cell.water[i] - *sample.ground);
            if (sample.observed) {
                record(observed, *sample.observed - *sample.ground);
            }
        }
    }
    if (exposed.meters > 0) {
        result.exposed.push_back(exposed);
    }
    if (buried.meters > 0) {
        result.buried.push_back(buried);
    }
    if (observed.meters > 0) {
        result.observed_above_ground.push_back(observed);
    }
}

struct Level {
    std::optional<bool> wet;
    std::optional<double> water;
    std::optional<double> ground;
};

Level At(const Location& here, std::size_t a, std::size_t b, double t) {
    const auto& start = here.sample(a);
    const auto& end = here.sample(b);
    Level level;
    if (here.cell().corners != 0) {
        level.water = std::lerp(here.cell().water[a], here.cell().water[b], t);
    }
    if (start.ground && end.ground) {
        level.ground = std::lerp(*start.ground, *end.ground, t);
    } else if (t == 0 || t == 1) {
        level.ground = t == 0 ? start.ground : end.ground;
    }
    // At a real node use its flag. At a fine-only node the coarse side has
    // no flag, so compare the two linearly interpolated surfaces there.
    if (t == 0 || t == 1) {
        level.wet = t == 0 ? start.wet : end.wet;
    } else if (!level.water) {
        level.wet = false;
    } else if (level.ground) {
        level.wet = *level.water > *level.ground;
    }
    return level;
}

// Left/right for an X boundary, lower/upper for a Z boundary. Check both ends
// of every overlap, including the fine vertices inside a coarse edge.
void CheckEdge(const Location& first, const Location& second, bool along_z, Report& result) {
    if (first.cell().corners == 0 && second.cell().corners == 0) {
        return;
    }
    const auto a = along_z ? first.point().z : first.point().x;
    const auto b = along_z ? second.point().z : second.point().x;
    const auto low = std::max(a, b);
    const auto high = std::min(a + first.patch.step, b + second.patch.step);
    if (low >= high) {
        return;
    }
    ++result.shared_segments;
    EdgeDifference issue{first.point(), second.point(), {}, 0, false, false};
    for (const auto coordinate : {low, high}) {
        const double ta =
            static_cast<double>(coordinate - a) / static_cast<double>(first.patch.step);
        const double tb =
            static_cast<double>(coordinate - b) / static_cast<double>(second.patch.step);
        const auto p = At(first, along_z ? 1u : 2u, 3, ta);
        const auto q = At(second, 0, along_z ? 2u : 1u, tb);
        const bool mismatch = p.wet && q.wet && *p.wet != *q.wet;
        // An absent sheet beside a buried dry extension is an ordinary bank.
        double delta = 0;
        if (p.water && q.water) {
            delta = std::abs(*p.water - *q.water);
        } else {
            const auto& drawn = p.water ? p : q;
            if (drawn.water && drawn.ground) {
                delta = std::max(0.0, *drawn.water - *drawn.ground);
            }
        }
        if (delta > issue.meters || (mismatch && issue.meters == 0)) {
            issue.at = along_z ? Point{issue.neighbour.x, coordinate}
                               : Point{coordinate, issue.neighbour.z};
            issue.meters = delta;
        }
        issue.wetness |= mismatch;
    }
    if (issue.wetness || issue.meters > 0) {
        issue.shore = first.shoreline() || second.shoreline();
        result.edges.push_back(issue);
    }
}

void Borders(const Patch& a, const Patch& b, Report& result) {
    const auto extent = static_cast<std::int64_t>(a.side - 1) * a.step;
    const bool right = a.origin.x + extent == b.origin.x;
    const bool above = a.origin.z + extent == b.origin.z;
    if (!right && !above) {
        return;
    }
    for (std::size_t i = 0; i + 1 < a.side; ++i) {
        for (std::size_t j = 0; j + 1 < b.side; ++j) {
            if (right) {
                CheckEdge({a, a.side - 2, i}, {b, 0, j}, true, result);
            }
            if (above) {
                CheckEdge({a, i, a.side - 2}, {b, j, 0}, false, result);
            }
        }
    }
}
} // namespace

std::optional<Patch> ReadLadder(const FarVolumeRenderMesh& mesh,
                                const FarWorldWaterObservation& source) {
    const auto tier = World::FarTierAt(mesh.request.key.tier);
    if (!tier || !mesh.water_complete || mesh.terrain_indices > mesh.indices.size() ||
        mesh.water_indices != mesh.indices.size() - mesh.terrain_indices ||
        source.content_identity() != mesh.request.field_identity) {
        return std::nullopt;
    }
    const auto origin = mesh.origin_meters;
    const auto edge = tier->tile_edge_meters;
    auto patch = Grid({origin.x, origin.z}, tier->sample_spacing_meters, 129);
    const auto position = [&](std::uint32_t index) {
        glm::dvec3 p(DecodeFarTilePosition(mesh.vertices[index], edge));
        p.y += static_cast<double>(origin.y);
        return p;
    };
    const auto indices = std::span(mesh.indices);
    if (!ReadGround(patch, indices.first(mesh.terrain_indices), mesh.vertices.size(), position) ||
        !ReadSheet(patch, indices.last(mesh.water_indices), mesh.vertices.size(), position)) {
        return std::nullopt;
    }
    const double unit = edge / kFarTileVerticalDivisor;
    const double bottom = static_cast<double>(origin.y);
    for (std::size_t i = 0; i < patch.samples.size(); ++i) {
        const auto x = origin.x + static_cast<std::int64_t>(i % patch.side) * patch.step;
        const auto z = origin.z + static_cast<std::int64_t>(i / patch.side) * patch.step;
        const auto sample = source.WaterSample(x, z);
        if (!sample) {
            return std::nullopt;
        }
        auto& node = patch.samples[i];
        node.wet = sample->wet;
        node.observed = bottom + unit * std::round((sample->surface_height - bottom) / unit);
    }
    return patch;
}

std::optional<Patch> ReadLegacy(const World::FarLodTile& tile,
                                const World::FarLodRegionMesh& ground,
                                const World::FarLodRegionMesh& water,
                                std::span<const std::uint8_t> wet) {
    constexpr std::int64_t extent = World::kFarLodRegionSizeMeters;
    if (tile.samples_per_side != World::FarLodSamplesPerSide(tile.tier) ||
        wet.size() != tile.sample_count()) {
        return std::nullopt;
    }
    auto patch = Grid({tile.rx * extent, tile.rz * extent},
                      World::FarLodSampleStepMeters(tile.tier),
                      tile.samples_per_side);
    for (std::size_t i = 0; i < wet.size(); ++i) {
        patch.samples[i].wet = (wet[i] & World::kFarLodSampleFlagWater) != 0;
    }
    const auto terrain_at = [&](std::uint32_t index) {
        glm::dvec3 p(ground.vertices[index].position);
        p.y -= FarLodSystem::kFarDepthBiasMeters;
        return p;
    };
    const auto water_at = [&](std::uint32_t index) {
        glm::dvec3 p(water.vertices[index].position);
        p.y -= FarLodSystem::kFarWaterDepthBiasMeters;
        return p;
    };
    if (!ReadGround(patch, ground.indices, ground.vertices.size(), terrain_at) ||
        !ReadSheet(patch, water.indices, water.vertices.size(), water_at)) {
        return std::nullopt;
    }
    return patch;
}

Report Inspect(std::span<const Patch> patches) {
    Report result;
    for (const auto& patch : patches) {
        for (std::size_t z = 0; z + 1 < patch.side; ++z) {
            for (std::size_t x = 0; x + 1 < patch.side; ++x) {
                const Location here{patch, x, z};
                CheckCell(here, result);
                if (x + 2 < patch.side) {
                    CheckEdge(here, {patch, x + 1, z}, true, result);
                }
                if (z + 2 < patch.side) {
                    CheckEdge(here, {patch, x, z + 1}, false, result);
                }
            }
        }
        for (const auto& neighbour : patches) {
            if (&neighbour != &patch) {
                Borders(patch, neighbour, result);
            }
        }
    }
    return result;
}

} // namespace Luminumbra::Rendering::WaterAudit
