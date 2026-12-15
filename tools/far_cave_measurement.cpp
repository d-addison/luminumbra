// Offline comparison of the two production coarse fields against the live V2 router.
#include "luminumbra/core/Types.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/FarDensityQuantization.h"
#include "world/FarTierTable.h"
#include "world/FarVolume.h"
#include "world/FarVolumeMesher.h"
#include "world/FarVolumeTile.h"
#include "world/TerrainPresetLoader.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <spdlog/common.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using Luminumbra::Vec3;
using Luminumbra::Systems::SHIELD_WorldSystem;
using namespace Luminumbra::World;
using nlohmann::json;

constexpr int kSeed = 1337;
constexpr int kX = -8192, kZ = 8192; // Common tile corner, beyond the noise cutoff.
constexpr int kNear = kFarTierTable[1].sample_spacing_meters;
constexpr int kWidth = kFarTierTable[2].tile_edge_meters;
constexpr int kBottom = -64, kTop = 128;
constexpr int kColumns = kWidth / kNear;
constexpr int kMinStep = kFarTierTable[2].sample_spacing_meters;

struct Column {
    std::array<bool, (kTop - kBottom) / kNear + 1> air{};
    int highest_solid = kBottom - kNear;
    int probe_y = 0;
    bool mouth = false;
};

std::vector<Column> Reference(const SHIELD_WorldSystem& world) {
    std::vector<Column> columns(static_cast<std::size_t>(kColumns) * kColumns);
    std::size_t index = 0;
    for (int z = 0; z < kWidth; z += kNear) {
        for (int x = 0; x < kWidth; x += kNear) {
            auto& column = columns.at(index++);
            Vec3 point(static_cast<float>(kX + x), 0, static_cast<float>(kZ + z));
            const float height = world.GetTerrainHeightAt(point.x, point.z);
            // At least one full near sample under the uncut terrain. An open
            // column must have an uninterrupted path from here to the sky.
            if (!std::isfinite(height) || height < kBottom + kNear || height >= kTop)
                throw std::runtime_error("V2 surface outside the comparison span");
            column.probe_y = (static_cast<int>(std::floor(height / kNear)) - 1) * kNear;
            for (int y = kBottom; y <= kTop; y += kNear) {
                point.y = static_cast<float>(y);
                const bool air = world.get_density_at_from_precalculated(point, height) >= 0;
                column.air.at(static_cast<std::size_t>((y - kBottom) / kNear)) = air;
                if (!air)
                    column.highest_solid = y;
            }
        }
    }

    // Give each doline one vote, independently of its area. Only count the
    // nearest V2 column to its centre if the live router actually opens it.
    const double cell = world.SurfaceBreakCellSize();
    if (!(cell > 0))
        throw std::runtime_error("cave_dense has no surface breaks");
    for (int cz = static_cast<int>(std::floor(kZ / cell)); cz * cell < kZ + kWidth; ++cz) {
        for (int cx = static_cast<int>(std::floor(kX / cell)); cx * cell < kX + kWidth; ++cx) {
            const auto feature = world.SurfaceBreakInCell(cx, cz);
            if (!feature.found)
                continue;
            const auto x = std::lround((feature.x - kX) / kNear);
            const auto z = std::lround((feature.z - kZ) / kNear);
            if (x >= 0 && x < kColumns && z >= 0 && z < kColumns)
                columns.at(static_cast<std::size_t>(z * kColumns + x)).mouth = true;
        }
    }
    return columns;
}

// Cache even homogeneous samples, which the sparse tile discards. Generation,
// meshing (including the normal halo) and reconstruction share one lattice.
class Lattice {
public:
    Lattice(const SHIELD_WorldSystem& world, FarCaveMode mode, int step, int phase)
        : world_(world)
        , mode_(mode)
        , step_(step)
        , phase_(phase)
        , samples_(kSide * kSide * kLayers, kFarLodSdfInvalid) {}

    std::int16_t Sample(int x, int y, int z) {
        const int layer = y + kZero;
        const auto row = static_cast<std::size_t>(layer) * kSide + static_cast<std::size_t>(z + 1);
        const auto index = row * kSide + static_cast<std::size_t>(x + 1);
        auto& value = samples_.at(index);
        if (value == kFarLodSdfInvalid) {
            const Vec3 p(static_cast<float>(kX + x * step_ - phase_),
                         static_cast<float>(y * step_),
                         static_cast<float>(kZ + z * step_));
            const float height = world_.GetTerrainHeightAt(p.x, p.z);
            value = QuantizeFarLodSdf(world_.SamplePristineFarDensity(
                p, height, static_cast<std::uint32_t>(step_), mode_));
            if (value == kFarLodSdfInvalid)
                throw std::runtime_error("non-finite far density");
            ++evaluations_;
        }
        return value;
    }

    int Evaluations() const {
        return evaluations_;
    }

    // Query a fixed V2 world point from the eight coarse corners. Integer
    // weights on the signed16 lattice keep zero crossings compiler independent.
    bool Air(int x, int y, int z) {
        x += phase_;
        const int ix = x / step_, iy = (y - kBottom) / step_ + kBottom / step_, iz = z / step_;
        const int dx = x - ix * step_, dy = y - iy * step_, dz = z - iz * step_;
        std::int64_t sum = 0;
        for (int c = 0; c < 2; ++c)
            for (int b = 0; b < 2; ++b)
                for (int a = 0; a < 2; ++a) {
                    if ((a && !dx) || (b && !dy) || (c && !dz))
                        continue;
                    sum += static_cast<std::int64_t>(Sample(ix + a, iy + b, iz + c)) *
                           (a ? dx : step_ - dx) * (b ? dy : step_ - dy) * (c ? dz : step_ - dz);
                }
        return sum >= 0;
    }

private:
    // One normal sample outside each inclusive boundary. The tallest
    // lattice is V3, with one brick below zero and two above it.
    static constexpr std::size_t kSide = kWidth / kMinStep + 3;
    static constexpr int kZero = -kBottom / kMinStep + 1;
    static constexpr int kLayers = kZero + kTop / kMinStep + 2;
    const SHIELD_WorldSystem& world_;
    FarCaveMode mode_;
    int step_, phase_;
    std::vector<std::int16_t> samples_;
    int evaluations_ = 0;
};

class Fraction {
public:
    void Count(bool hit) {
        hits_ += hit;
        ++total_;
    }
    json Result() const {
        if (!total_)
            throw std::runtime_error("empty reference population");
        return {hits_, total_};
    }

private:
    int hits_ = 0, total_ = 0;
};

json Measure(const SHIELD_WorldSystem& world,
             const std::vector<Column>& reference,
             std::size_t tier,
             FarCaveMode mode) {
    const auto dimensions = kFarTierTable.at(tier - 1);
    const int step = static_cast<int>(dimensions.sample_spacing_meters);
    const int edge = static_cast<int>(dimensions.tile_edge_meters);
    const int brick = static_cast<int>(dimensions.brick_edge_meters);
    Lattice field(world, mode, step, 0);
    // Material does not affect topology. The field token only binds
    // this in-memory generation to its mesher, never to a persistent cache.
    const FarVolumeRequest request{{tier, kX / edge, kZ / edge},
                                   {-brick, std::max(kTop, brick)},
                                   static_cast<std::uint64_t>(mode) + 1};
    const FarVolumeSampler sampler = [&](const FarVolumePosition& p) {
        const auto density = field.Sample(static_cast<int>((p.x - kX) / step),
                                          static_cast<int>(p.y / step),
                                          static_cast<int>((p.z - kZ) / step));
        return FarVolumeSample{DequantizeFarLodSdf(density), 0};
    };
    FarVolumeTile tile;
    FarVolumeMesh mesh;
    const std::size_t across = dimensions.tile_edge_meters / dimensions.brick_edge_meters;
    const auto max_bricks = 3 * across * across; // At most three complete brick layers.
    if (!BuildFarVolumeTile(request, {max_bricks, max_bricks}, sampler, tile))
        throw std::runtime_error("cave tile generation failed");
    if (!MeshFarVolumeTile(tile,
                           request.field_identity,
                           sampler,
                           {max_bricks * 64, 300'000, 600'000, 3'000'000},
                           mesh))
        throw std::runtime_error("cave tile meshing failed");

    const int unique_samples = field.Evaluations();
    Lattice shifted(world, mode, step, step / 2);
    Fraction silhouette, openings, mouths, false_openings, interior, flips;
    std::size_t index = 0;
    for (int z = 0; z < kWidth; z += kNear) {
        for (int x = 0; x < kWidth; x += kNear) {
            const auto& column = reference.at(index++);
            int highest = kBottom - kNear;
            for (int y = kBottom; y <= kTop; y += kNear) {
                const bool air = field.Air(x, y, z);
                if (!air)
                    highest = y;
                if (y <= column.probe_y) {
                    flips.Count(air != shifted.Air(x, y, z));
                    if (y <= column.probe_y - 3 * kNear &&
                        column.air.at(static_cast<std::size_t>((y - kBottom) / kNear)))
                        interior.Count(air);
                }
            }
            if (column.highest_solid >= kBottom)
                silhouette.Count(highest >= kBottom &&
                                 std::abs(highest - column.highest_solid) <= kNear);
            const bool open = highest < column.probe_y;
            if (column.highest_solid < column.probe_y) {
                openings.Count(open);
                if (column.mouth)
                    mouths.Count(open);
            } else {
                false_openings.Count(open);
            }
        }
    }
    return {{"tier", tier},
            {"mode", mode == FarCaveMode::BandLimited ? "BandLimited" : "BoxFiltered"},
            {"y_m", {request.span.min_y, request.span.max_y}},
            {"silhouette", silhouette.Result()},
            {"openings", openings.Result()},
            {"mouths", mouths.Result()},
            {"false_openings", false_openings.Result()},
            {"interior_air", interior.Result()},
            {"phase_flips", flips.Result()},
            {"generation_samples", tile.samples_evaluated},
            {"mesh_samples", mesh.samples_evaluated},
            {"unique_build_samples", unique_samples},
            {"bricks", tile.bricks.size()},
            {"triangles", mesh.indices.size() / 3}};
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc > 2)
            throw std::runtime_error("usage: luminumbra_far_cave_measurement [output.json]");
        spdlog::set_level(spdlog::level::off);
        const auto preset = Luminumbra::world::LoadTerrainPreset(
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/cave_dense.json");
        if (!preset.ok)
            throw std::runtime_error("cannot load cave_dense");
        const SHIELD_WorldSystem world(nullptr, nullptr, preset.params, kSeed);
        const auto scope = world.acquire_worldgen_sample_scope();
        const auto reference = Reference(world);
        json report{{"preset", "cave_dense"},
                    {"preset_content_hash", preset.preset_content_hash},
                    {"surface_sampling_revision", preset.params.surface_sampling_revision},
                    {"seed", kSeed},
                    {"origin_xz_m", {kX, kZ}},
                    {"reference_spacing_m", kNear},
                    {"reference_width_m", kWidth},
                    {"reference_y_m", {kBottom, kTop}},
                    {"count_tolerance", 0}};
        for (std::size_t tier = 3; tier <= 5; ++tier)
            for (const auto mode : {FarCaveMode::BandLimited, FarCaveMode::BoxFiltered})
                report["measurements"].push_back(Measure(world, reference, tier, mode));
        const auto output = report.dump(2) + "\n";
        if (argc == 2) {
            std::ofstream file;
            file.exceptions(std::ios::failbit | std::ios::badbit);
            file.open(argv[1]);
            file << output;
            file.close();
        }
        std::cout << output;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
