#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/LakeField.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <set>
#include <span>
#include <thread>
#include <vector>

namespace {
using Luminumbra::Systems::SHIELD_WorldSystem;
using Luminumbra::World::LakeField;
namespace fs = std::filesystem;

const fs::path kRoot = LUMINUMBRA_SOURCE_ROOT;

struct Hill {
    float x, z, peak, radius;
};

// Noise from cones, over ground from any function.
template<typename Ground>
LakeField Field(const std::vector<Hill>& hills,
                Ground ground,
                const LakeField* warm = nullptr,
                std::size_t cache_cells = LakeField::kDefaultCacheCells) {
    return LakeField(
        {.depth_m = 6.0f,
         .max_carve_m = 30.0f,
         .threshold = 0.5f,
         .floor_level_m = 0.0f,
         .cache_cells = cache_cells},
        [hills](std::span<const float> xs, std::span<const float> zs, std::span<float> out) {
            for (std::size_t i = 0; i < xs.size(); ++i) {
                out[i] = -1.0f;
                for (const Hill& hill : hills) {
                    const float distance = std::hypot(xs[i] - hill.x, zs[i] - hill.z);
                    out[i] =
                        std::max(out[i], hill.peak - (hill.peak - 0.5f) * distance / hill.radius);
                }
            }
        },
        [ground](std::span<const float> xs,
                 std::span<const float> zs,
                 std::span<float> bed,
                 std::span<float> hold) {
            for (std::size_t i = 0; i < xs.size(); ++i)
                bed[i] = hold[i] = ground(xs[i], zs[i]);
        },
        warm);
}

std::size_t LakesAround(const LakeField& field) {
    std::map<std::pair<std::int64_t, std::int64_t>, int> lakes;
    for (int z = -1; z <= 1; ++z)
        for (int x = -1; x <= 1; ++x)
            for (const auto& lake : *field.LakesNear(x, z))
                ++lakes[{lake->peak_x, lake->peak_z}];
    return lakes.size();
}

TEST(LakeField, TheLevelIsFlatAndBelowTheLowestShore) {
    // A plane that falls 1 m in 20 m.
    const auto ground = [](float x, float) {
        return 100.0f + x / 20.0f;
    };
    const auto field = Field({{300.0f, 300.0f, 0.9f, 200.0f}}, ground);
    int wet = 0;
    float level = 0.0f;
    for (float z = 60.0f; z < 540.0f; z += 4.0f) {
        for (float x = 60.0f; x < 540.0f; x += 4.0f) {
            const auto lake = LakeField::At(*field.LakesNear(0, 0), x, z);
            if (!lake)
                continue;
            if (level == 0.0f)
                level = lake->level;
            ASSERT_EQ(lake->level, level);
            const float bed = ground(x, z) - field.Carve(*lake, ground(x, z));
            wet += bed < level ? 1 : 0;
            for (const float dx : {-4.0f, 4.0f}) {
                if (!LakeField::At(*field.LakesNear(0, 0), x + dx, z)) {
                    EXPECT_GT(ground(x + dx, z), level) << x << ',' << z;
                }
            }
        }
    }
    EXPECT_GT(wet, 100);
}

TEST(LakeField, OfTwoTouchingLakesOnlyTheHigherPeakStays) {
    const auto flat = [](float, float) {
        return 50.0f;
    };
    const Hill high{200.0f, 300.0f, 0.9f, 150.0f}, low{900.0f, 300.0f, 0.8f, 150.0f};
    EXPECT_EQ(LakesAround(Field({high, low}, flat)), 2u);
    Hill near = low;
    near.x = 1000.0f;
    // 780 m apart: the shores meet within one bank of each other.
    const Hill wide{220.0f, 300.0f, 0.9f, 382.0f};
    near.radius = 382.0f;
    const auto field = Field({wide, near}, flat);
    ASSERT_EQ(LakesAround(field), 1u);
    const auto lakes = field.LakesNear(0, 0);
    ASSERT_EQ(lakes->size(), 1u);
    EXPECT_NEAR(static_cast<float>(lakes->front()->peak_x * LakeField::kPitchM), 220.0f, 12.0f);
}

TEST(LakeField, ALakeBesideARiverStaysBelowTheRiver) {
    // Flat ground at 70 m with a channel along x = 420 whose water stands at 64 m.
    const auto river = [](float x) {
        return std::abs(x - 420.0f) < 14.0f;
    };
    const LakeField field(
        {.depth_m = 6.0f, .max_carve_m = 30.0f, .threshold = 0.5f, .floor_level_m = 0.0f},
        [](std::span<const float> xs, std::span<const float> zs, std::span<float> out) {
            for (std::size_t i = 0; i < xs.size(); ++i)
                out[i] = 0.9f - 0.002f * std::hypot(xs[i] - 300.0f, zs[i] - 300.0f);
        },
        [river](std::span<const float> xs,
                std::span<const float>,
                std::span<float> bed,
                std::span<float> hold) {
            for (std::size_t i = 0; i < xs.size(); ++i) {
                bed[i] = river(xs[i]) ? 60.0f : 70.0f;
                hold[i] = river(xs[i]) ? 64.0f : 70.0f;
            }
        });
    const auto lakes = field.LakesNear(0, 0);
    ASSERT_EQ(lakes->size(), 1u);
    const auto& lake = *lakes->front();
    bool touches = false;
    for (std::int64_t node = lake.min_x; node < lake.min_x + lake.width; ++node)
        touches = touches || (river(static_cast<float>(node * LakeField::kPitchM)) &&
                              lake.holds(node, lake.peak_z));
    EXPECT_LE(lake.level, touches ? 63.5f : 69.5f);
    EXPECT_GT(lake.level, 60.0f);
}

TEST(LakeField, AHillThatPeaksInTheNextCellGivesNoSecondLake) {
    // The slope crosses x = 768, the border of the first cell.
    const auto field = Field({{800.0f, 300.0f, 0.9f, 300.0f}}, [](float, float) { return 50.0f; });
    EXPECT_EQ(LakesAround(field), 1u);
}

TEST(LakeField, ColumnsAreTheSameInEveryOrderAndFromAWarmCache) {
    std::vector<Hill> hills;
    for (int i = 0; i < 60; ++i)
        hills.push_back({static_cast<float>(i * 977 % 4600) - 2300.0f,
                         static_cast<float>(i * 1811 % 4600) - 2300.0f,
                         0.6f + 0.006f * static_cast<float>(i),
                         120.0f + static_cast<float>(i * 53 % 300)});
    const auto ground = [](float x, float z) {
        return 80.0f + 6.0f * std::sin(x / 90.0f) + 5.0f * std::cos(z / 70.0f);
    };
    std::vector<std::pair<float, float>> columns;
    for (float z = -1500.0f; z < 1500.0f; z += 37.0f)
        for (float x = -1500.0f; x < 1500.0f; x += 37.0f)
            columns.emplace_back(x, z);
    const auto read = [&](const LakeField& field, bool backwards) {
        std::vector<float> levels(columns.size(), -1.0f);
        for (std::size_t n = 0; n < columns.size(); ++n) {
            const std::size_t i = backwards ? columns.size() - 1 - n : n;
            const auto [x, z] = columns[i];
            const auto lakes = field.LakesNear(LakeField::CellOf(x), LakeField::CellOf(z));
            if (const auto lake = LakeField::At(*lakes, x, z))
                levels[i] = lake->level + lake->weight;
        }
        return levels;
    };
    const auto forward_field = Field(hills, ground);
    const auto forward = read(forward_field, false);
    EXPECT_GT(std::ranges::count_if(forward, [](float level) { return level > 0.0f; }), 100);
    EXPECT_EQ(read(Field(hills, ground), true), forward);
    EXPECT_EQ(read(forward_field, true), forward) << "warm";
    const auto adopted = Field(hills, ground, &forward_field);
    EXPECT_EQ(read(adopted, false), forward);
    EXPECT_EQ(adopted.work().noise_samples, 0u) << "an adopted lake is not computed again";
    const auto shared = Field(hills, ground);
    std::vector<std::vector<float>> results(4);
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < 4; ++i)
            threads.emplace_back(
                [&, i] { results[static_cast<std::size_t>(i)] = read(shared, i % 2); });
    }
    for (const auto& result : results)
        EXPECT_EQ(result, forward);
    EXPECT_EQ(shared.work().noise_samples, forward_field.work().noise_samples)
        << "threads that need the same lake wait for one of them";
    EXPECT_EQ(shared.work().ground_samples, forward_field.work().ground_samples);
}

TEST(LakeField, AThreadWorksOnOtherCellsWhileAnotherIsBusyWithOne) {
    std::promise<void> release;
    const auto released = release.get_future().share();
    std::atomic<int> calls = 0;
    const LakeField field(
        {},
        [&](std::span<const float>, std::span<const float>, std::span<float> out) {
            std::ranges::fill(out, -1.0f); // no lake anywhere, so a cell needs one shape
            if (++calls == 1)
                released.wait();
        },
        [](auto, auto, auto, auto) {});
    {
        const std::jthread first([&] { field.LakesNear(0, 0); });
        while (calls == 0)
            std::this_thread::yield();
        const std::jthread second([&] { field.LakesNear(0, 0); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (calls < 9 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        EXPECT_EQ(calls, 9) << "the other eight cells do not wait for the first";
        release.set_value();
    }
    EXPECT_EQ(calls, 9) << "no cell is computed twice";
    EXPECT_LE(field.work().waits, 1u);
    EXPECT_TRUE(field.known(0, 0));
}

TEST(LakeField, TheCacheKeepsNoMoreThanItNeedsAndStaysWithinItsSize) {
    const auto flat = [](float, float) {
        return 80.0f;
    };
    const auto lakes = Field({{300.0f, 300.0f, 0.9f, 200.0f}}, flat);
    ASSERT_EQ(lakes.LakesNear(0, 0)->size(), 1u);
    // The noise of a whole reach is 64 KB. This lake is some 400 m across, a seventh of that.
    EXPECT_LT(lakes.memory().bytes, 24u * 1024u);

    // The shape table holds an eighth of the cells; each neighborhood of a dry field adds nine.
    const auto dry = Field({}, flat, nullptr, LakeField::kMaxCacheCells);
    const auto shapes = LakeField::kMaxCacheCells / 8;
    for (std::size_t i = 0; i < shapes / 9 + 50; ++i)
        dry.LakesNear(3 * static_cast<int>(i), 0);
    EXPECT_EQ(dry.memory().shapes, shapes);
}

TEST(LakeField, EvictionKeepsReadersAliveAndRebuildsTheSameLake) {
    const auto ground = [](float, float) {
        return 50.0f;
    };
    std::vector<Hill> hills;
    for (int i : {0, 4, 8})
        hills.push_back({static_cast<float>(i * LakeField::kCellM + 300), 300.0f, 0.9f, 120.0f});
    const auto field = Field(hills, ground, nullptr, 8);
    const auto pinned = field.LakesNear(0, 0);
    ASSERT_EQ(pinned->size(), 1u);
    const auto first = LakeField::At(*pinned, 310.0f, 320.0f);
    ASSERT_TRUE(first);
    const auto warm = Field(hills, ground, &field, 8);
    EXPECT_EQ(warm.LakesNear(0, 0), pinned);
    for (int i = 1; i <= 8; ++i)
        ASSERT_EQ(warm.LakesNear(i, 0)->size(), i % 4 == 0 ? 1u : 0u);
    EXPECT_FALSE(field.known(0, 0));
    const auto stats = field.cache_stats();
    EXPECT_EQ(stats.shapes.entries, 1u);
    EXPECT_EQ(stats.candidates.entries, 2u);
    EXPECT_EQ(stats.neighborhoods.entries, 8u);
    EXPECT_GT(stats.shapes.built, stats.shapes.entries);
    EXPECT_GT(stats.candidates.built, stats.candidates.entries);
    EXPECT_GT(stats.neighborhoods.built, stats.neighborhoods.entries);
    EXPECT_GT(stats.shape_bytes, 0u);
    EXPECT_GT(stats.lake_bytes, 0u);
    EXPECT_GT(stats.neighborhood_bytes, 0u);
    EXPECT_EQ(stats.payload_bytes, stats.shape_bytes + stats.lake_bytes + stats.neighborhood_bytes);
    const auto rebuilt = field.LakesNear(0, 0);
    ASSERT_EQ(rebuilt->size(), 1u);
    EXPECT_NE(rebuilt->front(), pinned->front());
    EXPECT_EQ(rebuilt->front()->field, pinned->front()->field);
    const auto again = LakeField::At(*rebuilt, 310.0f, 320.0f);
    ASSERT_TRUE(again);
    EXPECT_EQ(std::bit_cast<std::uint32_t>(first->level),
              std::bit_cast<std::uint32_t>(again->level));
    EXPECT_EQ(std::bit_cast<std::uint32_t>(first->weight),
              std::bit_cast<std::uint32_t>(again->weight));
}

std::vector<fs::path> Presets() {
    std::vector<fs::path> presets;
    for (const auto& entry : fs::directory_iterator(kRoot / "worlds/atlas/presets"))
        presets.push_back(entry.path());
    std::ranges::sort(presets);
    return presets;
}

// Groups of wet columns on the 8 m grid that touch.
int Bodies(const std::vector<std::pair<int, int>>& columns) {
    std::set<std::pair<int, int>> left(columns.begin(), columns.end());
    int bodies = 0;
    while (!left.empty()) {
        ++bodies;
        std::vector<std::pair<int, int>> open{*left.begin()};
        left.erase(left.begin());
        while (!open.empty()) {
            const auto [x, z] = open.back();
            open.pop_back();
            for (int dz = -8; dz <= 8; dz += 8)
                for (int dx = -8; dx <= 8; dx += 8)
                    if (left.erase({x + dx, z + dz}) != 0)
                        open.emplace_back(x + dx, z + dz);
        }
    }
    return bodies;
}

// #2959: lakes stood up to 48 m in the air where nothing held them. Every lake column of every
// shipped preset, against its neighbours 4 m away: water may only end against higher ground.
class ShippedLakes : public testing::TestWithParam<fs::path> {};

TEST_P(ShippedLakes, WaterEndsAgainstHigherGround) {
    const auto preset = Luminumbra::world::LoadTerrainPreset(GetParam(), kRoot / "data");
    ASSERT_TRUE(preset.ok);
    constexpr float kStep = 4.0f, kReach = 1200.0f;
    constexpr float kWorstDrop = 1.0f, kWorstStep = 1.0f;
    for (const std::uint32_t seed : {424242u, 7u, 1959u}) {
        const SHIELD_WorldSystem world(nullptr, nullptr, preset.params, static_cast<int>(seed));
        int wet = 0, open = 0;
        std::vector<std::pair<int, int>> columns;
        float drop = 0.0f, drop_x = 0.0f, drop_z = 0.0f, step = 0.0f, step_x = 0.0f, step_z = 0.0f;
        for (float z = -kReach; z < kReach; z += 2.0f * kStep) {
            for (float x = -kReach; x < kReach; x += 2.0f * kStep) {
                const auto water = world.GeneratedWaterAt(x, z);
                if (water.source != SHIELD_WorldSystem::WaterSource::Lake ||
                    water.level <= world.GetTerrainHeightAt(x, z) + 0.1f)
                    continue;
                ++wet;
                columns.emplace_back(static_cast<int>(std::lround(x)),
                                     static_cast<int>(std::lround(z)));
                for (const auto& [dx, dz] :
                     {std::pair{kStep, 0.0f}, {-kStep, 0.0f}, {0.0f, kStep}, {0.0f, -kStep}}) {
                    const float ground = world.GetTerrainHeightAt(x + dx, z + dz);
                    const auto beside = world.GeneratedWaterAt(x + dx, z + dz);
                    const float fall = water.level - std::max(ground, beside.level);
                    if (fall > drop)
                        drop = fall, drop_x = x, drop_z = z;
                    open += fall > kWorstDrop ? 1 : 0;
                    // Two wet neighbours share one surface, whichever source each has. The one
                    // exception is a real lip: a river whose bed is above the water it falls to.
                    const float jump = std::abs(water.level - beside.level);
                    if (beside.source == SHIELD_WorldSystem::WaterSource::River &&
                        ground > water.level)
                        continue;
                    if (beside.level > ground + 0.1f && jump > step)
                        step = jump, step_x = x, step_z = z;
                }
            }
        }
        std::cout << GetParam().stem().string() << " seed " << seed << ": " << Bodies(columns)
                  << " lakes, area " << static_cast<float>(wet) * 64.0f / 10000.0f
                  << " ha, open edges " << open << ", worst drop " << drop << " m, worst step "
                  << step << " m\n";
        EXPECT_LE(drop, kWorstDrop) << "seed " << seed << " at " << drop_x << ',' << drop_z;
        EXPECT_LE(step, kWorstStep) << "seed " << seed << " at " << step_x << ',' << step_z;
    }
}

// A cold lake cell costs up to tens of milliseconds, so jobs compute it before the player arrives.
TEST(LakeField, StreamingComputesTheLakesAroundThePlayerInJobs) {
    const auto preset = Luminumbra::world::LoadTerrainPreset(
        kRoot / "worlds/atlas/presets/temperate_forest.json", kRoot / "data");
    ASSERT_TRUE(preset.ok);
    Luminumbra::JobSystem jobs;
    jobs.startup();
    {
        SHIELD_WorldSystem world(&jobs, nullptr, preset.params, 424242);
        world.debug_set_streaming_radius_cap(1);
        entt::registry registry;
        const auto ready = [&](float x) {
            for (float dz = -640.0f; dz <= 640.0f; dz += 128.0f)
                for (float dx = -640.0f; dx <= 640.0f; dx += 128.0f)
                    if (!world.LakesReadyAt(x + dx, dz))
                        return false;
            return true;
        };
        EXPECT_FALSE(ready(0.0f));
        for (const float x : {0.0f, 4000.0f}) {
            for (int frame = 0; frame < 2000 && !ready(x); ++frame) {
                world.update(registry, Luminumbra::Vec3(x, 40, 0), nullptr);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            EXPECT_TRUE(ready(x)) << "at " << x;
        }
        world.wait_for_streaming_jobs();
    }
    jobs.shutdown();
}

INSTANTIATE_TEST_SUITE_P(Presets,
                         ShippedLakes,
                         testing::ValuesIn(Presets()),
                         [](const auto& preset) { return preset.param.stem().string(); });
} // namespace
