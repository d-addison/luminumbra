// The land presets measured as a walker meets them: relief, calm ground, sight lines, one great
// landmark within a walk, and a watercourse that runs on. The limits are in
// test/fixtures/worldgen/look_limits.json and are never loosened to let a preset pass.

#include "diagnostics/LandLookWorld.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <thread>

namespace {
using namespace Luminumbra::World::Look;
using Json = nlohmann::json;
namespace fs = std::filesystem;
const fs::path root = LUMINUMBRA_SOURCE_ROOT;

Json Limits() {
    std::ifstream in(root / "test/fixtures/worldgen/look_limits.json");
    return Json::parse(in);
}

std::vector<int> Seeds(const Json& limits) {
    std::vector<int> seeds;
    for (const auto& s : limits.at("seeds"))
        seeds.push_back(s.get<int>());
    return seeds;
}

unsigned Workers() {
    return std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
}

TEST(TerrainLook, EveryLimitedPresetShips) {
    const Json limits = Limits();
    ASSERT_FALSE(limits.at("presets").empty());
    for (const auto& [name, _] : limits.at("presets").items())
        EXPECT_TRUE(fs::exists(root / "worlds/atlas/presets" / (name + ".json"))) << name;
}

// Each seed has its real spawn, judged on its own against every spawn limit, and far starts that
// the checker invents 1.5 km away, judged as a separate named share. A world that gives a seed
// fewer than two far starts is not measured well enough to pass.
TEST(TerrainLook, GreenKarstAndSteppedRiversMeetTheirLimitsAtEveryRealSpawnAndMostFarStarts) {
    const Json limits = Limits();
    const Params params = ParamsFrom(limits.at("measure"));
    const auto seeds = Seeds(limits);
    for (const auto& [name, preset_limits] : limits.at("presets").items()) {
        SCOPED_TRACE(name);
        const auto rows =
            PresetRows(root / "worlds/atlas/presets" / (name + ".json"), seeds, params, Workers());
        for (const int seed : seeds) {
            std::size_t spawns = 0, far_starts = 0;
            for (const auto& row : rows) {
                if (row.at("seed") != seed)
                    continue;
                spawns += row.at("start_kind") == "spawn";
                far_starts += row.at("start_kind") == "far";
            }
            EXPECT_EQ(spawns, 1u) << "seed " << seed;
            EXPECT_GE(far_starts, 2u) << "seed " << seed << " found too few far starts";
        }
        for (const auto& problem : RowsViolate(rows, preset_limits))
            ADD_FAILURE() << name << ": " << problem;
    }
}

// The same limits must fail land that lacks the look: the flat-lands world has no relief, no
// landmark and no watercourse, so both sets of limits have to reject it. Two seeds are enough
// for land that has no seed to it.
TEST(TerrainLook, FlatLandsDoNotPassTheLandPresetLimits) {
    const Json limits = Limits();
    const Params params = ParamsFrom(limits.at("measure"));
    const std::vector<int> seeds{Seeds(limits).front(), Seeds(limits).back()};
    const auto rows =
        PresetRows(root / "worlds/atlas/presets/flat_lands.json", seeds, params, Workers());
    ASSERT_FALSE(rows.empty());
    EXPECT_FALSE(RowsViolate(rows, limits.at("presets").at("stepped_rivers")).empty());
    EXPECT_FALSE(RowsViolate(rows, limits.at("presets").at("green_karst")).empty());
}

} // namespace
