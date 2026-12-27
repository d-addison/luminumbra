// The land looks of made-up grids: each measure of LandLook.h must pass land that has the
// thing and fail land that lacks it. The presets themselves are measured in
// land_look_world_test.cpp.

#include "diagnostics/LandLook.h"

#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>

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
    EXPECT_NE(row["source_kind"].get<std::string>(), "lake");
}

TEST(TerrainLook, LimitsNameEveryMissingMetricAndBoundsBothWays) {
    const Json row = {{"a", 5}, {"flag", true}};
    EXPECT_TRUE(
        Violations(row, Json{{"a", {{"min", 5}, {"max", 5}}}, {"flag", {{"min", 1}}}}).empty());
    EXPECT_EQ(Violations(row, Json{{"a", {{"min", 6}}}}).size(), 1u);
    EXPECT_EQ(Violations(row, Json{{"a", {{"max", 4}}}}).size(), 1u);
    EXPECT_EQ(Violations(row, Json{{"nothing", {{"min", 0}}}}).size(), 1u);
}

TEST(TerrainLook, ShareLimitsNeedEnoughRowsToPass) {
    const Json limits = {{"limits", {{"a", {{"min", 0}}}}},
                         {"share_limits", {{"b", {{"min", 1}, {"share", 0.8}}}}}};
    std::vector<Json> rows;
    for (int i = 0; i < 10; ++i)
        rows.push_back({{"a", 1}, {"b", i < 8 ? 1 : 0}});
    EXPECT_TRUE(RowsViolate(rows, limits).empty());
    rows[7]["b"] = 0; // 7 of 10
    EXPECT_FALSE(RowsViolate(rows, limits).empty());
    rows[7]["b"] = 1;
    rows[0]["a"] = -1; // one row breaks a limit that every row must meet
    EXPECT_FALSE(RowsViolate(rows, limits).empty());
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

} // namespace
