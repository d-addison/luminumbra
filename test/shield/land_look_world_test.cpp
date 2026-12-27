// The land presets measured as a walker meets them: relief, calm ground, sight lines, one great
// landmark within a walk, and a watercourse that runs on. The limits are in
// test/fixtures/worldgen/look_limits.json and are never loosened to let a preset pass.

#include "diagnostics/LandLookWorld.h"
#include "diagnostics/LimitLedger.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <thread>

namespace {
using namespace Luminumbra::World::Look;
using Json = nlohmann::json;
namespace fs = std::filesystem;
namespace Ledger = Luminumbra::World::Ledger;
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

// One line of RowsViolate as a ledger reading: "<where> min|max <limit> got <value>" or
// "far start <metric> met by <share> of <n> far starts, needs <share>". The key is the text
// that names the miss; anything else is kept whole under a value no limit can meet.
std::pair<std::string, Ledger::Reading> AsReading(const std::string& problem) {
    if (const auto got = problem.find(" got "); got != std::string::npos) {
        const auto min = problem.rfind(" min ", got);
        const auto max = problem.rfind(" max ", got);
        const bool upper = max != std::string::npos && (min == std::string::npos || max > min);
        const auto edge = upper ? max : min;
        if (edge != std::string::npos)
            return {
                problem.substr(0, got),
                {std::stod(problem.substr(got + 5)), std::stod(problem.substr(edge + 5)), upper}};
    }
    if (problem.starts_with("far start ")) {
        const auto met = problem.find(" met by ");
        const auto needs = problem.find(", needs ");
        if (met != std::string::npos && needs != std::string::npos)
            return {
                problem.substr(0, met),
                {std::stod(problem.substr(met + 8)), std::stod(problem.substr(needs + 8)), false}};
    }
    return {problem, {0, 1, false}};
}

// Each seed has its real spawn, judged on its own against every spawn limit, and far starts that
// the checker invents 1.5 km away, judged as a separate named share. A world that gives a seed
// fewer than two far starts is not measured well enough to pass.
TEST(TerrainLook, GreenKarstAndSteppedRiversMeetTheirLimitsAtEveryRealSpawnAndMostFarStarts) {
    const Json limits = Limits();
    const Params params = ParamsFrom(limits.at("measure"));
    const auto seeds = Seeds(limits);
    std::ifstream held(root / "test/fixtures/worldgen/look_ledger.json");
    ASSERT_TRUE(held.good()) << "test/fixtures/worldgen/look_ledger.json";
    const Json ledger = Json::parse(held);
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
        const auto problems = RowsViolate(rows, preset_limits);
        const auto path = root / "worlds/atlas/presets" / (name + ".json");
        if (!Ledger::Marked(path)) {
            // An unmarked preset meets every limit, as always.
            for (const auto& problem : problems)
                ADD_FAILURE() << name << ": " << problem;
            EXPECT_FALSE(ledger.contains(name)) << name << " is in the ledger but not marked";
            continue;
        }
        // A marked preset still misses limits that are never lowered: every one is printed and
        // compared with the ledger, so a new, worse or gone miss fails.
        Ledger::Readings now;
        for (const auto& problem : problems) {
            std::cout << "[experimental] " << name << ": " << problem << "\n";
            const auto [key, reading] = AsReading(problem);
            now[key] = reading;
        }
        EXPECT_FALSE(now.empty()) << name << " misses no limit: remove its marker and ledger";
        for (const auto& complaint : Ledger::Compare(name, now, ledger.value(name, Json::object())))
            ADD_FAILURE() << complaint << "\n  measured ledger entry: " << Ledger::Record(now);
    }
    for (const auto& [name, entry] : ledger.items())
        EXPECT_TRUE(limits.at("presets").contains(name) &&
                    Ledger::Marked(root / "worlds/atlas/presets" / (name + ".json")))
            << name << " is in the ledger but is not a marked, limited preset";
}

// The window sampler fills the largest step between two probes along each cell edge from the
// generator itself: every edge between two dry cells, measured again here with one metre
// probes, and none for a cell that holds water.
TEST(TerrainLook, TheWindowSamplerMeasuresEdgeStepsOnTheGeneratedGround) {
    const auto preset = Luminumbra::world::LoadTerrainPreset(
        root / "worlds/atlas/presets/green_karst.json", root / "data");
    ASSERT_TRUE(preset.ok);
    Generator world(nullptr, nullptr, preset.params, Seeds(Limits()).front());
    const auto starts = Starts(world);
    ASSERT_FALSE(starts.empty());
    const Grid grid = SampleWindow(world, starts.front());
    const double tangent = std::tan(Params{}.walk_degrees * 0.017453293);
    const auto steepest = [&](float x, float z, float dx, float dz) {
        float before = world.GetTerrainHeightAt(x, z), step = 0;
        for (int i = 1; i <= kPitchM / kProbeM; ++i) {
            const float h = world.GetTerrainHeightAt(x + dx * static_cast<float>(i * kProbeM),
                                                     z + dz * static_cast<float>(i * kProbeM));
            step = std::max(step, std::abs(h - before));
            before = h;
        }
        return step;
    };
    // Water along an edge: a probe on every second metre, between the two centres, that stands at
    // or below the generated water level.
    const auto wet_between = [&](float x, float z, float dx, float dz) {
        for (int i = 1; i < kPitchM / kProbeM; ++i) {
            if ((i * kProbeM) % kWaterProbeM != 0)
                continue;
            const float wx = x + dx * static_cast<float>(i * kProbeM);
            const float wz = z + dz * static_cast<float>(i * kProbeM);
            if (world.GetTerrainHeightAt(wx, wz) <= world.GeneratedWaterAt(wx, wz).level)
                return true;
        }
        return false;
    };
    int checked = 0, cliffs_east = 0, cliffs_south = 0, wet_edges = 0;
    for (int z = 0; z + 1 < grid.side; z += 5) {
        for (int x = 0; x + 1 < grid.side; x += 3) {
            const Cell& cell = grid.at(x, z);
            if (cell.wet != Wet::None) {
                EXPECT_EQ(cell.step_east, 0.f);
                EXPECT_EQ(cell.step_south, 0.f);
                continue;
            }
            if (grid.at(x + 1, z).wet == Wet::None) {
                EXPECT_NEAR(cell.step_east, steepest(grid.world_x(x), grid.world_z(z), 1, 0), 1e-3);
                cliffs_east += cell.step_east > tangent * grid.probe_m;
                const bool wet = wet_between(grid.world_x(x), grid.world_z(z), 1, 0);
                EXPECT_EQ(cell.water_east, wet) << x << "," << z;
                wet_edges += wet;
                ++checked;
            }
            if (grid.at(x, z + 1).wet == Wet::None) {
                EXPECT_NEAR(
                    cell.step_south, steepest(grid.world_x(x), grid.world_z(z), 0, 1), 1e-3);
                cliffs_south += cell.step_south > tangent * grid.probe_m;
                const bool wet = wet_between(grid.world_x(x), grid.world_z(z), 0, 1);
                EXPECT_EQ(cell.water_south, wet) << x << "," << z;
                wet_edges += wet;
                ++checked;
            }
        }
    }
    EXPECT_GT(checked, 5000);
    // The towers stand with sheer sides: the window holds steps in both directions that the body
    // could not climb, so a sampler that left either direction empty is caught.
    EXPECT_GT(cliffs_east, 0);
    EXPECT_GT(cliffs_south, 0);
    // Some edges of the window run through water between two dry cells, so a sampler that never
    // sets the flag is caught as well.
    EXPECT_GT(wet_edges, 0);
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
