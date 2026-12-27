// The land looks of made-up grids: each measure of LandLook.h must pass land that has the
// thing and fail land that lacks it. The presets themselves are measured in
// land_look_world_test.cpp.

#include "diagnostics/LandLook.h"

#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>

namespace {
using namespace Luminumbra::World::Look;
using Json = nlohmann::json;

constexpr int kSide = 257;
constexpr int kMid = kSide / 2;

Grid MakeGrid() {
    Grid g;
    g.side = kSide;
    g.pitch = 8;
    g.origin_x = -1024;
    g.origin_z = -1024;
    g.start_x = kMid;
    g.start_z = kMid;
    g.cells.resize(static_cast<std::size_t>(kSide) * kSide);
    return g;
}

void FillSlopes(Grid& g) {
    auto h = [&](int x, int z) {
        return g.at(std::clamp(x, 0, g.side - 1), std::clamp(z, 0, g.side - 1)).height;
    };
    for (int z = 0; z < g.side; ++z)
        for (int x = 0; x < g.side; ++x) {
            const float dx =
                std::max(std::abs(h(x, z) - h(x - 1, z)), std::abs(h(x, z) - h(x + 1, z))) /
                g.pitch;
            const float dz =
                std::max(std::abs(h(x, z) - h(x, z - 1)), std::abs(h(x, z) - h(x, z + 1))) /
                g.pitch;
            g.at(x, z).slope = std::atan(std::sqrt(dx * dx + dz * dz)) * 57.29578f;
        }
}

// Flat land with one cone 150 m high whose centre stands `cells` east of the walker.
Grid ConeAt(int cells) {
    Grid g = MakeGrid();
    for (int z = 0; z < g.side; ++z)
        for (int x = 0; x < g.side; ++x) {
            const float d = std::hypot(static_cast<float>(x - (kMid + cells)) * 8.f,
                                       static_cast<float>(z - kMid) * 8.f);
            g.at(x, z).height = std::max(0.f, 150.f - d * 0.5f);
        }
    FillSlopes(g);
    return g;
}

// One river running south with a lake at its head. `step_m` is the drop at each of five falls
// (0 for a smooth slope); `gap_every` removes a block of rows from the water when > 0.
Grid RiverGrid(float step_m, int gap_every) {
    Grid g = MakeGrid();
    for (int z = 100; z < kSide; ++z) {
        const int x = kMid + static_cast<int>(10 * std::sin(static_cast<float>(z) * 0.1f));
        auto& c = g.at(x, z);
        const float level = step_m > 0 ? 60.f - step_m * static_cast<float>((z - 100) / 30)
                                       : 60.f - static_cast<float>(z - 100) * 0.4f;
        c.wet = Wet::River;
        c.level = level;
        c.height = level - 1;
        if (gap_every > 0 && z % gap_every < 5)
            c.wet = Wet::None;
    }
    for (int z = 92; z < 100; ++z)
        for (int x = 120; x < 137; ++x) {
            auto& c = g.at(x, z);
            c.wet = Wet::Lake;
            c.level = 60;
            c.height = 55;
        }
    FillSlopes(g);
    return g;
}

// Every cell gets one slope, whatever its heights say: the sampler of a world measures slope on
// metre differences, so a riser narrower than a cell leaves both of its cells gentle.
void SetSlopes(Grid& g, float degrees) {
    for (auto& c : g.cells)
        c.slope = degrees;
}

// Lifts a ring around the walker (64 to 96 m out) to `height`, except within `gap_degrees` of due
// east. A negative gap closes the ring.
void Ring(Grid& g, float height, float gap_degrees) {
    for (int z = 0; z < g.side; ++z)
        for (int x = 0; x < g.side; ++x) {
            const float dx = static_cast<float>(x - kMid) * 8.f,
                        dz = static_cast<float>(z - kMid) * 8.f;
            const float d = std::hypot(dx, dz);
            const float angle = std::abs(std::atan2(dz, dx)) * 57.29578f;
            if (d >= 64 && d <= 96 && !(angle < gap_degrees))
                g.at(x, z).height = height;
        }
}

// The cone of ConeAt(75) on land that has also climbed `rise` m from column kMid + 30 on. The
// edge from column kMid + 29 to it was probed and its largest step between two probes is `step`.
Grid ConeBehindARiser(float rise, float step) {
    Grid g = ConeAt(75);
    for (int z = 0; z < g.side; ++z) {
        for (int x = kMid + 30; x < g.side; ++x)
            g.at(x, z).height += rise;
        g.at(kMid + 29, z).step_east = step;
    }
    SetSlopes(g, 10.f);
    return g;
}

// The cone of ConeAt(75) with a river between two columns that lies between the cell centres.
Grid ConeBehindANarrowRiver(int ford_rows) {
    Grid g = ConeAt(75);
    for (int z = 0; z < g.side; ++z)
        g.at(kMid + 30, z).water_east = std::abs(z - kMid) >= ford_rows;
    return g;
}

TEST(TerrainLook, FlatLandHasNoReliefAndNoLandmark) {
    Grid g = MakeGrid();
    FillSlopes(g);
    const Json row = Measure(g, Params{});
    EXPECT_FLOAT_EQ(row["relief_m"].get<float>(), 0.f);
    EXPECT_FALSE(row["landmark_seen"].get<bool>());
    EXPECT_FALSE(row["landmark_in_reach"].get<bool>());
    const Json limits = {{"relief_m", {{"min", 100}}}};
    EXPECT_FALSE(Violations(row, limits).empty());
}

TEST(TerrainLook, LandmarkCountsOnlyWithinTheOwnersWalk) {
    const Params params;
    // The foot of the cone is 150 m / 0.5 = 300 m from its centre, and the walk ends 48 m from it.
    const struct {
        int cells;
        bool reach;
    } cases[] = {{25, false}, {75, true}, {120, true}};
    for (const auto& c : cases) {
        const Json row = Measure(ConeAt(c.cells), params);
        EXPECT_EQ(row["landmark_in_reach"].get<bool>(), c.reach)
            << "cone " << c.cells << " cells away, path " << row["landmark_path_m"];
        if (c.reach) {
            EXPECT_GE(row["landmark_path_m"].get<float>(), params.path_min_m);
            EXPECT_LE(row["landmark_path_m"].get<float>(), params.path_max_m);
        }
    }
}

TEST(TerrainLook, LandmarkBehindALongDetourIsOutOfReach) {
    Grid g = ConeAt(75);
    for (int z = 0; z <= kMid + 80; ++z)
        for (int x = kMid + 30; x < kMid + 33; ++x) {
            g.at(x, z).wet = Wet::Lake;
            g.at(x, z).level = 5;
        }
    FillSlopes(g);
    const Json row = Measure(g, Params{});
    EXPECT_TRUE(row["landmark_seen"].get<bool>());
    EXPECT_FALSE(row["landmark_in_reach"].get<bool>()) << "path " << row["landmark_path_m"];
}

TEST(TerrainLook, LandmarkEncircledByWaterCannotBeWalkedTo) {
    Grid g = ConeAt(75);
    for (int z = 0; z < g.side; ++z)
        for (int x = 0; x < g.side; ++x) {
            const float d = std::hypot(static_cast<float>(x - (kMid + 75)) * 8.f,
                                       static_cast<float>(z - kMid) * 8.f);
            if (d > 150 && d < 260) {
                g.at(x, z).wet = Wet::Lake;
                g.at(x, z).level = 5;
            }
        }
    FillSlopes(g);
    const Json row = Measure(g, Params{});
    EXPECT_TRUE(row["landmark_seen"].get<bool>());
    EXPECT_FALSE(row["landmark_in_reach"].get<bool>());
}

TEST(TerrainLook, ASmallerLandmarkThanTheOwnerAsksIsNotOne) {
    Grid g = ConeAt(75);
    for (auto& c : g.cells)
        c.height *= 0.5f; // 75 m of relief
    FillSlopes(g);
    const Json row = Measure(g, Params{});
    EXPECT_FALSE(row["landmark_in_reach"].get<bool>());
}

TEST(TerrainLook, SteppedCourseWithALakeSourcePassesTheRiverMeasures) {
    const Json row = Measure(RiverGrid(4.f, 0), Params{});
    EXPECT_GE(row["falls_on_course"].get<int>(), 3);
    EXPECT_GE(row["course_m"].get<float>(), 600.f);
    EXPECT_GE(row["course_drop_m"].get<float>(), 17.f);
    EXPECT_GE(row["river_continuity"].get<float>(), 0.99f);
    EXPECT_TRUE(row["has_source"].get<bool>());
    EXPECT_EQ(row["source_kind"].get<std::string>(), "lake");
}

TEST(TerrainLook, SmoothSlopeHasNoFalls) {
    const Json row = Measure(RiverGrid(0.f, 0), Params{});
    EXPECT_EQ(row["falls_on_course"].get<int>(), 0);
}

TEST(TerrainLook, BrokenWaterFailsContinuity) {
    const Json whole = Measure(RiverGrid(4.f, 0), Params{});
    const Json broken = Measure(RiverGrid(4.f, 12), Params{});
    EXPECT_LT(broken["river_continuity"].get<float>(), 0.6f);
    EXPECT_LT(broken["river_continuity"].get<float>(), whole["river_continuity"].get<float>());
    const Json limits = {{"river_continuity", {{"min", 0.6}}}};
    EXPECT_TRUE(Violations(whole, limits).empty());
    EXPECT_FALSE(Violations(broken, limits).empty());
}

TEST(TerrainLook, ARiverWithoutAHeadHasNoSource) {
    Grid g = RiverGrid(4.f, 0);
    for (auto& c : g.cells)
        if (c.wet == Wet::Lake)
            c.wet = Wet::None; // the head is now dry land inside the window
    const Json row = Measure(g, Params{});
    EXPECT_EQ(row["source_kind"].get<std::string>(), "none");
    EXPECT_FALSE(row["has_source"].get<bool>());
}

TEST(TerrainLook, ARiverThatMerelyEntersTheWindowHasNoShownSource) {
    Grid g = MakeGrid();
    for (int z = 0; z < kSide; ++z) {
        auto& c = g.at(kMid, z);
        c.wet = Wet::River;
        c.level = 60.f - static_cast<float>(z) * 0.4f;
        c.height = c.level - 1;
    }
    FillSlopes(g);
    const Json row = Measure(g, Params{});
    EXPECT_EQ(row["source_kind"].get<std::string>(), "edge");
    EXPECT_FALSE(row["has_source"].get<bool>());
}

TEST(TerrainLook, LimitsNameEveryMissingMetricAndBoundsBothWays) {
    const Json row = {{"a", 5}, {"flag", true}};
    EXPECT_TRUE(
        Violations(row, Json{{"a", {{"min", 5}, {"max", 5}}}, {"flag", {{"min", 1}}}}).empty());
    EXPECT_EQ(Violations(row, Json{{"a", {{"min", 6}}}}).size(), 1u);
    EXPECT_EQ(Violations(row, Json{{"a", {{"max", 4}}}}).size(), 1u);
    EXPECT_EQ(Violations(row, Json{{"nothing", {{"min", 0}}}}).size(), 1u);
}

TEST(TerrainLook, SharesCountOnlyLandAndSplitItBySlope) {
    // Columns 0..31 are cliffs, 32..95 are slopes a body can walk but not calmly, 96.. are calm.
    // Columns 200..209 are a lake, so land is 247 of 257 columns.
    Grid g = MakeGrid();
    for (int z = 0; z < kSide; ++z)
        for (int x = 0; x < kSide; ++x) {
            auto& c = g.at(x, z);
            c.slope = x < 32 ? 60.f : (x < 96 ? 30.f : 10.f);
            if (x >= 200 && x < 210) {
                c.wet = Wet::Lake;
                c.level = 5;
            }
        }
    const Json row = Measure(g, Params{});
    EXPECT_NEAR(row["steep_share"].get<double>(), 32.0 / 247.0, 1e-9);
    EXPECT_NEAR(row["calm_share"].get<double>(), 151.0 / 247.0, 1e-9);
    EXPECT_NEAR(row["walkable_share"].get<double>(), 215.0 / 247.0, 1e-9);
    EXPECT_NEAR(row["water_share"].get<double>(), 10.0 / 257.0, 1e-9);
    EXPECT_DOUBLE_EQ(row["river_share"].get<double>(), 0.0);

    const Json limits = {{"walkable_share", {{"min", 0.65}}},
                         {"calm_share", {{"min", 0.40}}},
                         {"steep_share", {{"max", 0.25}}}};
    EXPECT_TRUE(Violations(row, limits).empty());
    // A grid of cliffs breaks all three.
    SetSlopes(g, 60.f);
    EXPECT_EQ(Violations(Measure(g, Params{}), limits).size(), 3u);
}

TEST(TerrainLook, TowerShareIsTheLandThatRisesOverTheLandmarkRise) {
    const Grid cone = ConeAt(0);
    std::size_t high = 0;
    for (const auto& c : cone.cells)
        high += c.height >= 100.f; // the lowest ground of the window is 0
    ASSERT_GT(high, 0u);
    EXPECT_NEAR(Measure(cone, Params{})["tower_share"].get<double>(),
                static_cast<double>(high) / static_cast<double>(cone.cells.size()),
                1e-9);
    Grid flat = MakeGrid();
    FillSlopes(flat);
    EXPECT_DOUBLE_EQ(Measure(flat, Params{})["tower_share"].get<double>(), 0.0);
}

TEST(TerrainLook, StartRiseSaysWhetherTheWalkerStandsOnATower) {
    const Json limits = {{"start_rise_m", {{"max", 40}}}};
    const Json on_top = Measure(ConeAt(0), Params{});
    EXPECT_NEAR(on_top["start_rise_m"].get<double>(), 150.0, 1e-3);
    EXPECT_FALSE(Violations(on_top, limits).empty());
    const Json below = Measure(ConeAt(75), Params{});
    EXPECT_NEAR(below["start_rise_m"].get<double>(), 0.0, 1e-3);
    EXPECT_TRUE(Violations(below, limits).empty());
}

TEST(TerrainLook, SightLinesAreOpenOnlyWhereNothingRisesAboveTheEye) {
    Grid flat = MakeGrid();
    FillSlopes(flat);
    EXPECT_DOUBLE_EQ(Measure(flat, Params{})["sight_open"].get<double>(), 1.0);

    Grid walled = MakeGrid();
    Ring(walled, 20.f, -1.f);
    FillSlopes(walled);
    EXPECT_DOUBLE_EQ(Measure(walled, Params{})["sight_open"].get<double>(), 0.0);

    Grid gap = MakeGrid();
    Ring(gap, 20.f, 60.f);
    FillSlopes(gap);
    const double open = Measure(gap, Params{})["sight_open"].get<double>();
    EXPECT_GT(open, 0.15) << "the gap to the east is open";
    EXPECT_LT(open, 0.40) << "the rest of the ring is not";
}

TEST(TerrainLook, ALandmarkBehindARidgeIsNotSeen) {
    EXPECT_TRUE(Measure(ConeAt(75), Params{})["landmark_seen"].get<bool>());
    // The ridge stands 90 m, under the landmark rise, and above the line of sight at 240 m.
    Grid g = ConeAt(75);
    for (int z = 0; z < g.side; ++z)
        for (int x = kMid + 30; x < kMid + 33; ++x)
            g.at(x, z).height = std::max(g.at(x, z).height, 90.f);
    FillSlopes(g);
    const Json row = Measure(g, Params{});
    EXPECT_FALSE(row["landmark_seen"].get<bool>());
    EXPECT_FALSE(row["landmark_in_reach"].get<bool>());
}

TEST(TerrainLook, ReachShareFallsWhenCliffsWallTheWalkerIn) {
    Grid open = MakeGrid();
    FillSlopes(open);
    EXPECT_DOUBLE_EQ(Measure(open, Params{})["reach_share"].get<double>(), 1.0);

    Grid walled = MakeGrid();
    Ring(walled, 50.f, -1.f);
    FillSlopes(walled);
    EXPECT_LT(Measure(walled, Params{})["reach_share"].get<double>(), 0.05);

    // A pass through the wall opens the whole land again.
    Grid pass = MakeGrid();
    Ring(pass, 50.f, 40.f);
    FillSlopes(pass);
    EXPECT_GT(Measure(pass, Params{})["reach_share"].get<double>(), 0.95);
}

// A ring of cliff edges (step 6 m) around the walker, 80 m out, with the side `open_side` left
// without one: 0 east, 1 west, 2 north, 3 south, -1 none. Every side is crossed by a different
// choice of the cell that holds the probed edge: the cell walked from when going east or south,
// the cell walked to when going west or north.
Grid CliffRing(int open_side) {
    constexpr int kRadius = 10;
    Grid g = MakeGrid();
    FillSlopes(g);
    for (int k = -kRadius; k <= kRadius; ++k) {
        if (open_side != 0)
            g.at(kMid + kRadius, kMid + k).step_east = 6.f;
        if (open_side != 1)
            g.at(kMid - kRadius - 1, kMid + k).step_east = 6.f;
        if (open_side != 2)
            g.at(kMid + k, kMid - kRadius - 1).step_south = 6.f;
        if (open_side != 3)
            g.at(kMid + k, kMid + kRadius).step_south = 6.f;
    }
    return g;
}

TEST(TerrainLook, ACliffEdgeIsNotWalkedInAnyDirection) {
    // A closed ring holds the walker in a few hundred cells of the 66000 around it.
    EXPECT_LT(Measure(CliffRing(-1), Params{})["reach_share"].get<double>(), 0.02);
    // Opening any one side lets it out to the whole land: each side is read from its own cell.
    for (const int side : {0, 1, 2, 3}) {
        SCOPED_TRACE("open side " + std::to_string(side));
        EXPECT_GT(Measure(CliffRing(side), Params{})["reach_share"].get<double>(), 0.95);
    }
}

TEST(TerrainLook, ARiserNarrowerThanACellIsNotWalked) {
    const Params params;
    const double tangent = std::tan(params.walk_degrees * 0.017453293);
    const double coarse = tangent * 8.0;           // the largest rise between two centres: 9.5 m
    const double probe = tangent * Grid{}.probe_m; // the largest step between two probes: 1.2 m
    ASSERT_LT(6.0, coarse);
    ASSERT_LT(1.0, probe);
    ASSERT_GT(6.0, probe);
    // Six metres over one cell are a ramp when every probe step is 1 m: a slope of 45 degrees.
    const Json ramp = Measure(ConeBehindARiser(6.f, 1.f), params);
    EXPECT_TRUE(ramp["landmark_in_reach"].get<bool>());
    EXPECT_GE(ramp["reach_share"].get<double>(), 0.99);
    // The same six metres in one step of the edge are a cliff the walker cannot climb, though
    // both centres are close in height.
    const Json cliff = Measure(ConeBehindARiser(6.f, 6.f), params);
    EXPECT_TRUE(cliff["landmark_seen"].get<bool>());
    EXPECT_FALSE(cliff["landmark_in_reach"].get<bool>());
    EXPECT_TRUE(cliff["landmark"].is_null());
    EXPECT_LT(cliff["reach_share"].get<double>(), 0.7);
    // A grid without probes still refuses a rise over what one cell may climb.
    ASSERT_GT(14.0, coarse);
    const Json tall = Measure(ConeBehindARiser(14.f, 0.f), params);
    EXPECT_TRUE(tall["landmark_seen"].get<bool>());
    EXPECT_FALSE(tall["landmark_in_reach"].get<bool>());
    EXPECT_TRUE(tall["landmark"].is_null());
    EXPECT_LT(tall["reach_share"].get<double>(), 0.7);
}

TEST(TerrainLook, AWallOrGorgeBetweenCellsOfEqualHeightIsNotWalked) {
    // Both centres stand at the same height: only the probes along the edge see the drop.
    const Json gorge = Measure(ConeBehindARiser(0.f, 8.f), Params{});
    EXPECT_TRUE(gorge["landmark_seen"].get<bool>());
    EXPECT_FALSE(gorge["landmark_in_reach"].get<bool>());
    EXPECT_LT(gorge["reach_share"].get<double>(), 0.7);
    const Json flat = Measure(ConeBehindARiser(0.f, 0.f), Params{});
    EXPECT_TRUE(flat["landmark_in_reach"].get<bool>());
    EXPECT_GE(flat["reach_share"].get<double>(), 0.99);
}

TEST(TerrainLook, ARiverNarrowerThanACellIsNotWalkedAcrossExceptAtAFord) {
    const Json whole = Measure(ConeBehindANarrowRiver(0), Params{});
    EXPECT_TRUE(whole["landmark_seen"].get<bool>());
    EXPECT_FALSE(whole["landmark_in_reach"].get<bool>());
    EXPECT_LT(whole["reach_share"].get<double>(), 0.7);
    // Three rows without water are a ford: the walk goes there and across.
    const Json ford = Measure(ConeBehindANarrowRiver(2), Params{});
    EXPECT_TRUE(ford["landmark_in_reach"].get<bool>());
    EXPECT_GE(ford["reach_share"].get<double>(), 0.99);
}

// Rows of a preset: 6 real spawns and 24 far starts, every metric "b" passing.
std::vector<Json> PresetRowsOfSixSeeds() {
    std::vector<Json> rows;
    for (int seed = 0; seed < 6; ++seed) {
        rows.push_back({{"start_kind", "spawn"}, {"seed", seed}, {"a", 1}, {"b", 1}});
        for (int far = 0; far < 4; ++far)
            rows.push_back({{"start_kind", "far"}, {"seed", seed}, {"a", 1}, {"b", 1}});
    }
    return rows;
}

const Json kRowLimits = {{"limits", {{"a", {{"min", 0}}}}},
                         {"spawn_limits", {{"b", {{"min", 1}}}}},
                         {"far_start_limits", {{"b", {{"min", 1}, {"share", 0.8}}}}}};

TEST(TerrainLook, EveryRealSpawnMustPassOnItsOwn) {
    auto rows = PresetRowsOfSixSeeds();
    EXPECT_TRUE(RowsViolate(rows, kRowLimits).empty());
    // One failing spawn of six among thirty rows stays under any share of all rows.
    rows[5]["b"] = 0; // the spawn of seed 1
    const auto broken = RowsViolate(rows, kRowLimits);
    ASSERT_EQ(broken.size(), 1u);
    EXPECT_NE(broken[0].find("spawn seed 1"), std::string::npos) << broken[0];
}

TEST(TerrainLook, FarStartsAreOneNamedShareApartFromTheSpawns) {
    auto rows = PresetRowsOfSixSeeds();
    // 24 far starts and a share of 0.8: 4 may fail, 5 may not.
    int failed = 0;
    for (auto& row : rows) {
        if (row["start_kind"] == "far" && failed < 4) {
            row["b"] = 0;
            ++failed;
        }
    }
    EXPECT_TRUE(RowsViolate(rows, kRowLimits).empty());
    for (auto& row : rows) {
        if (row["start_kind"] == "far" && row["b"] == 1) {
            row["b"] = 0;
            break;
        }
    }
    const auto broken = RowsViolate(rows, kRowLimits);
    ASSERT_EQ(broken.size(), 1u);
    EXPECT_NE(broken[0].find("far start"), std::string::npos) << broken[0];
}

TEST(TerrainLook, EveryRowMeetsTheLimitsOfAllRowsAndStartsAreNamed) {
    auto rows = PresetRowsOfSixSeeds();
    rows[1]["a"] = -1; // a far start breaks a limit that every row must meet
    EXPECT_EQ(RowsViolate(rows, kRowLimits).size(), 1u);
    rows[1]["a"] = 1;
    rows[0].erase("start_kind");
    EXPECT_FALSE(RowsViolate(rows, kRowLimits).empty());
    // Without far starts the far limits cannot be met; without a spawn the spawn limits cannot.
    std::vector<Json> only_spawns, only_far;
    for (const auto& row : PresetRowsOfSixSeeds())
        (row["start_kind"] == "spawn" ? only_spawns : only_far).push_back(row);
    EXPECT_FALSE(RowsViolate(only_spawns, kRowLimits).empty());
    EXPECT_FALSE(RowsViolate(only_far, kRowLimits).empty());
}

TEST(TerrainLook, ParamsKeepTheOwnersNumbersUnlessTheFileNamesThem) {
    const Params d = ParamsFrom(Json::object());
    EXPECT_FLOAT_EQ(d.landmark_rise_m, 100.f);
    EXPECT_FLOAT_EQ(d.path_min_m, 400.f);
    EXPECT_FLOAT_EQ(d.path_max_m, 900.f);
    const Params p = ParamsFrom(Json{{"path_max_m", 700}});
    EXPECT_FLOAT_EQ(p.path_max_m, 700.f);
    EXPECT_FLOAT_EQ(p.path_min_m, 400.f);
}

TEST(TerrainLook, TheWalkableSlopeIsThePlayersAndNoFileSetsIt) {
    EXPECT_FLOAT_EQ(Params{}.walk_degrees, Luminumbra::World::kPlayerMaxSlopeDegrees);
    EXPECT_THROW(ParamsFrom(Json{{"walk_degrees", 70}}), std::invalid_argument);
}

} // namespace
