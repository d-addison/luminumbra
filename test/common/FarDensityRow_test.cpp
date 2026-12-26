#include "luminumbra_common/systems/FarDensityRow.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Luminumbra::MaterialType;
using Luminumbra::Vec3;
using Luminumbra::Systems::FarDensityRow;
using Luminumbra::Systems::SHIELD_WorldSystem;
using Luminumbra::Systems::TerrainGenParams;
using Luminumbra::World::FarCaveMode;
using Luminumbra::World::FarVolumePosition;
using Luminumbra::World::FarVolumeSample;

TerrainGenParams Preset(const std::string& name) {
    const std::filesystem::path root(LUMINUMBRA_SOURCE_ROOT);
    const auto preset =
        Luminumbra::world::LoadTerrainPreset(root / "worlds/atlas/presets" / (name + ".json"));
    if (!preset.ok)
        throw std::runtime_error("Could not load preset " + name);
    auto params = preset.params;
    params.biome_table_path = (root / "data/common/biomes.json").string();
    return params;
}

// One tile as the frozen capture walks it: X, then Y, then Z, in batches. Every
// sample is compared with the scalar field, which keeps nothing between calls.
class TileWalk {
public:
    static constexpr std::uint32_t kSide = 35, kRows = 12, kSlices = 2;

    void Compare(const SHIELD_WorldSystem& world,
                 FarDensityRow& row,
                 std::int64_t origin_x,
                 std::int64_t origin_z,
                 std::uint32_t spacing,
                 FarCaveMode mode) {
        const auto at = [&](std::int64_t origin, std::uint32_t i) {
            return origin + std::int64_t{i} * spacing;
        };
        const auto top = static_cast<std::int64_t>(world.GetTerrainHeightAt(
                             static_cast<float>(origin_x), static_cast<float>(origin_z))) +
                         2 * std::int64_t{spacing};
        for (std::uint32_t z = 0; z < kSlices; ++z) {
            std::vector<float> heights;
            for (std::uint32_t x = 0; x < kSide; ++x)
                heights.push_back(world.GetTerrainHeightAt(static_cast<float>(at(origin_x, x)),
                                                           static_cast<float>(at(origin_z, z))));
            for (std::uint32_t y = 0; y < kRows; ++y)
                for (std::uint32_t x = 0; x < kSide; x += FarDensityRow::kBatch) {
                    const auto count = std::min<std::size_t>(FarDensityRow::kBatch, kSide - x);
                    const FarVolumePosition first{
                        at(origin_x, x), top - std::int64_t{y} * spacing, at(origin_z, z)};
                    std::vector<FarVolumeSample> output(count);
                    row.Sample(first,
                               spacing,
                               mode,
                               x,
                               std::span<const float>(heights).subspan(x, count),
                               output);
                    for (std::size_t i = 0; i < count; ++i)
                        CompareSample(
                            world,
                            {static_cast<float>(at(first.x, static_cast<std::uint32_t>(i))),
                             static_cast<float>(first.y),
                             static_cast<float>(first.z)},
                            heights[x + i],
                            spacing,
                            mode,
                            output[i]);
                }
        }
    }
    void CompareSample(const SHIELD_WorldSystem& world,
                       const Vec3& p,
                       float height,
                       std::uint32_t spacing,
                       FarCaveMode mode,
                       const FarVolumeSample& actual) {
        const auto material = p.y < height - 4.0f ? MaterialType::Stone
                                                  : world.SurfaceVertexMaterial(p.x, p.z, height);
        const auto density = world.SamplePristineFarDensity(p, height, spacing, mode);
        materials.insert(actual.material);
        mismatches +=
            actual.material != static_cast<std::uint8_t>(material) ||
            std::bit_cast<std::uint32_t>(actual.density) != std::bit_cast<std::uint32_t>(density);
        ++samples;
    }

    std::set<std::uint8_t> materials;
    std::size_t samples = 0, mismatches = 0;
};

// One row object outlives every change here: seed, preset, tile, spacing and
// cave mode. Nothing cached for one may answer for the next.
TEST(FarDensityRow, ReusedRowMatchesTheScalarFieldAcrossSeedsPresetsAndTiles) {
    TileWalk walk;
    SHIELD_WorldSystem world(nullptr, nullptr, Preset("default"), 1337);
    FarDensityRow row(world);
    for (const char* preset : {"default", "caverns", "mountains", "flat_lands"}) {
        world.set_params(Preset(preset));
        ASSERT_TRUE(world.biomes_enabled());
        for (const int seed : {1337, 424242}) {
            world.set_seed(seed);
            for (const std::uint32_t spacing : {4u, 8u, 16u, 32u, 64u})
                for (const auto mode : {FarCaveMode::BandLimited, FarCaveMode::BoxFiltered})
                    // Both sides of a tile border, across zero, and far negative.
                    for (const std::int64_t origin : {-32 * 64, 0, -1048576}) {
                        const auto before = walk.mismatches;
                        walk.Compare(world, row, origin, origin, spacing, mode);
                        EXPECT_EQ(walk.mismatches, before)
                            << preset << " seed=" << seed << " spacing=" << spacing
                            << " mode=" << static_cast<int>(mode) << " origin=" << origin;
                    }
        }
    }
    EXPECT_GT(walk.materials.size(), 3u);
}

TEST(FarDensityRow, SurfaceMaterialIsLookedUpOncePerColumn) {
    SHIELD_WorldSystem world(nullptr, nullptr, Preset("default"), 1337);
    FarDensityRow row(world);
    const std::vector<float> heights(8, 10.0f);
    std::vector<FarVolumeSample> output(8);
    const auto sample = [&](FarVolumePosition p, std::uint32_t spacing, const auto& h) {
        row.Sample(p, spacing, FarCaveMode::BandLimited, 0, h, output);
        return row.MaterialLookups();
    };
    EXPECT_EQ(sample({0, 0, 0}, 4, heights), 0u); // Deep samples are stone, without a lookup.
    EXPECT_EQ(sample({0, 8, 0}, 4, heights), 8u);
    EXPECT_EQ(sample({0, 40, 0}, 4, heights), 8u); // The same columns, higher up.
    EXPECT_EQ(sample({0, 40, 4}, 4, heights), 16u);
    EXPECT_EQ(sample({0, 40, 4}, 8, heights), 24u);
    EXPECT_EQ(sample({64, 40, 4}, 8, heights), 32u);
    EXPECT_EQ(sample({64, 40, 4}, 8, std::vector<float>(8, 11.0f)), 40u);
    world.set_seed(7);
    EXPECT_EQ(sample({64, 40, 4}, 8, std::vector<float>(8, 11.0f)), 48u);
    world.set_params(Preset("mountains"));
    EXPECT_EQ(sample({64, 40, 4}, 8, std::vector<float>(8, 11.0f)), 56u);
}

// Heights are inputs, so a batch can sit exactly on the depth where caves start.
TEST(FarDensityRow, NoiseIsSkippedOnlyWhereNoSampleCanReadIt) {
    auto params = Preset("caverns");
    params.surface_breaks_enabled = false;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    FarDensityRow row(world);
    constexpr float cap = 18.0f; // kCaveSurfaceCapDepth
    const float below = std::nextafter(cap, 0.0f), above = std::nextafter(cap, 100.0f);
    struct Case {
        const char* name;
        std::vector<float> heights;
        bool skipped;
    };
    // Sampled at Y zero, so the height is the depth and -0 and +0 both occur.
    const std::vector<Case> cases{
        {"signed zero", {0.0f, -0.0f, 1.0f, -1.0f}, true},
        {"exact cap", {cap, cap, cap, cap}, true},
        {"below cap", {below, cap, below, 0.0f}, true},
        // The blend of one ulp is far below a density ulp, but it is not zero.
        {"one past cap", {below, cap, 0.0f, above}, false},
        {"one deep", {0.0f, 40.0f, 0.0f, -0.0f}, false},
        {"all deep", {40.0f, 60.0f, 80.0f, 24.0f}, false},
    };
    TileWalk walk;
    std::int64_t z = 0;
    for (const auto& c : cases) {
        for (const std::uint32_t spacing : {4u, 8u}) {
            const auto skipped = row.SkippedNoiseBatches();
            const auto batches = row.NoiseBatches();
            std::vector<FarVolumeSample> output(c.heights.size());
            row.Sample({0, 0, ++z}, spacing, FarCaveMode::BandLimited, 0, c.heights, output);
            EXPECT_EQ(row.NoiseBatches() - batches, 1u) << c.name;
            EXPECT_EQ(row.SkippedNoiseBatches() - skipped, c.skipped ? 1u : 0u) << c.name;
            for (std::size_t i = 0; i < output.size(); ++i)
                walk.CompareSample(world,
                                   {static_cast<float>(i * spacing), 0.0f, static_cast<float>(z)},
                                   c.heights[i],
                                   spacing,
                                   FarCaveMode::BandLimited,
                                   output[i]);
            EXPECT_EQ(walk.mismatches, 0u) << c.name << " spacing=" << spacing;
        }
    }
}
} // namespace
