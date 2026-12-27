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

TEST(TerrainLook, GreenKarstAndSteppedRiversMeetTheirLimitsOnEverySeedAndStart) {
    const Json limits = Limits();
    const Params params = ParamsFrom(limits.at("measure"));
    const auto seeds = Seeds(limits);
    for (const auto& [name, preset_limits] : limits.at("presets").items()) {
        SCOPED_TRACE(name);
        const auto rows =
            PresetRows(root / "worlds/atlas/presets" / (name + ".json"), seeds, params, Workers());
        ASSERT_GE(rows.size(), seeds.size()) << "every seed has at least its spawn";
        for (const auto& problem : RowsViolate(rows, preset_limits))
            ADD_FAILURE() << name << ": " << problem;
    }
}

// The same limits must fail land that lacks the look: the flat-lands world has no relief, no
// landmark and no watercourse, so both sets of limits have to reject it.
TEST(TerrainLook, FlatLandsDoNotPassTheLandPresetLimits) {
    const Json limits = Limits();
    const Params params = ParamsFrom(limits.at("measure"));
    const auto rows =
        PresetRows(root / "worlds/atlas/presets/flat_lands.json", Seeds(limits), params, Workers());
    ASSERT_FALSE(rows.empty());
    for (const auto& row : rows)
        EXPECT_LT(row.at("relief_m").get<double>(), 100.0) << row.dump();
    EXPECT_FALSE(RowsViolate(rows, limits.at("presets").at("stepped_rivers")).empty());
    EXPECT_FALSE(RowsViolate(rows, limits.at("presets").at("green_karst")).empty());
}

} // namespace
