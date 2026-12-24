#include "AcousticPaths.h"
#include "AcousticWorldLink.h"
#include "acoustic_test_world.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>

namespace Luminumbra::Client::Audio {
namespace {

using AcousticTest::BlockWorld;

std::shared_ptr<const AcousticGrid> Build(BlockWorld& world, const glm::vec3& listener) {
    AcousticGridBuilder builder;
    return builder.Update(listener, world, AcousticGrid::kBricks);
}

// Two rooms side by side with a two-metre wall at x 8..10.
constexpr glm::vec3 kListener{4.5f, 2.5f, 5.5f};
constexpr glm::vec3 kSource{13.5f, 2.5f, 5.5f};
void CarveRooms(BlockWorld& world) {
    world.Set({{0, 1, 0}, {8, 6, 12}});
    world.Set({{10, 1, 0}, {18, 6, 12}});
}
const AcousticTest::Box kDoor{{8, 1, 9}, {10, 4, 11}};
const AcousticTest::Box kPlug{{8, 1, 9}, {10, 4, 11}, 1};

AcousticPath SolveOne(BlockWorld& world, const glm::vec3& listener, const glm::vec3& source) {
    AcousticPathSolver solver;
    AcousticPath path;
    const AcousticPathSource sources[]{{source, 0.3f}};
    EXPECT_EQ(solver.Solve(*Build(world, listener), {}, listener, sources, {&path, 1}), 1u);
    return path;
}

float Level(const AcousticPath& path) {
    return 20.0f * std::log10(path.gain);
}

TEST(AcousticGrid, RaycastFindsWallAndNormal) {
    BlockWorld world;
    CarveRooms(world);
    const auto grid = Build(world, kListener);
    const auto hit = grid->Raycast(kListener, {1.0f, 0.0f, 0.0f}, 50.0f);
    if (!hit)
        FAIL();
    EXPECT_NEAR(hit->distance, 3.5f, 1e-3f);
    EXPECT_EQ(hit->normal, glm::vec3(-1.0f, 0.0f, 0.0f));
    EXPECT_FALSE(grid->Raycast(kListener, {1.0f, 0.0f, 0.0f}, 3.0f));
    EXPECT_NEAR(grid->SolidLength(kListener, kSource)[1], 2.0f, 1e-3f);
}

TEST(AcousticGrid, NegativeCoordinatesAgreeWithTheWorld) {
    BlockWorld world;
    world.Set({{-20, -9, -7}, {-3, -2, 5}});
    const auto grid = Build(world, {-10.5f, -5.5f, -1.5f});
    for (int z = -10; z < 8; ++z)
        for (int y = -12; y < 1; ++y)
            for (int x = -24; x < 0; ++x)
                ASSERT_EQ(grid->At(grid->LocalCell(glm::vec3(x, y, z) + 0.5f)), world.At({x, y, z}))
                    << x << ' ' << y << ' ' << z;
}

TEST(AcousticGrid, DigCopiesOnlyItsBrickAndUpdatesAreBounded) {
    BlockWorld world;
    CarveRooms(world);
    AcousticGridBuilder builder;
    std::size_t updates = 0;
    while (builder.Update(kListener, world)) {
        EXPECT_LE(builder.last_fills(), AcousticGridBuilder::kDefaultFills);
        ASSERT_LT(++updates, 200u);
    }
    EXPECT_EQ(world.fills, AcousticGrid::kBricks);
    world.Set(kDoor);
    EXPECT_TRUE(builder.Update(kListener, world));
    EXPECT_EQ(builder.last_fills(), 1u);
    EXPECT_FALSE(builder.Update(kListener, world));
}

TEST(AcousticGrid, BuiltGridsDoNotChange) {
    BlockWorld world;
    CarveRooms(world);
    AcousticGridBuilder builder;
    const auto before = builder.Update(kListener, world, AcousticGrid::kBricks);
    world.Set(kDoor);
    const auto after = builder.Update(kListener, world, AcousticGrid::kBricks);
    const glm::vec3 door(8.5f, 2.5f, 9.5f);
    EXPECT_NE(before->At(before->LocalCell(door)), 0);
    EXPECT_EQ(after->At(after->LocalCell(door)), 0);
}

TEST(AcousticGrid, DensityBecomesCells) {
    // Ground surface at world height 21 in brick 1 (16..32).
    std::vector<float> density(17 * 17 * 17);
    std::vector<float> heights(17 * 17, 21.0f);
    for (std::size_t z = 0; z < 17; ++z)
        for (std::size_t y = 0; y < 17; ++y)
            for (std::size_t x = 0; x < 17; ++x)
                density[x + 17 * (y + 17 * z)] = 16.0f + static_cast<float>(y) - 21.0f;
    std::vector<std::uint8_t> materials(density.size(), 0);
    std::array<std::uint8_t, AcousticBrick::kCells> cells{};
    ASSERT_TRUE(AcousticCellsFromDensity(density, materials, heights, 1, cells));
    EXPECT_EQ(cells[AcousticBrick::Index(3, 5, 3)], 0);
    EXPECT_EQ(cells[AcousticBrick::Index(3, 4, 3)], 2);
    EXPECT_EQ(cells[AcousticBrick::Index(3, 0, 3)], 1);
    EXPECT_FALSE(AcousticCellsFromDensity(std::span(density).first(100), {}, {}, 1, cells));
}

TEST(AcousticPaths, DiggingAnOpeningIsHeardAndClosingItIsToo) {
    BlockWorld world;
    CarveRooms(world);
    const AcousticPath closed = SolveOne(world, kListener, kSource);
    world.Set(kDoor);
    const AcousticPath open = SolveOne(world, kListener, kSource);
    world.Set(kPlug);
    const AcousticPath plugged = SolveOne(world, kListener, kSource);

    EXPECT_EQ(closed.visible, 0.0f);
    EXPECT_EQ(closed.path_m, 0.0f);
    EXPECT_LT(Level(closed), -25.0f);
    EXPECT_GT(Level(open), Level(closed) + 10.0f);
    EXPECT_LT(Level(open), -3.0f);
    EXPECT_GT(open.path_m, 9.0f);
    EXPECT_LT(open.path_m, 14.0f);
    EXPECT_LT(open.low_pass_hz, kOpenLowPassHz);
    // Heard from the doorway, not through the wall.
    EXPECT_GT(open.apparent.z, 8.0f);
    EXPECT_LT(open.apparent.x, 11.0f);
    EXPECT_EQ(plugged.gain, closed.gain);
    EXPECT_EQ(plugged.low_pass_hz, closed.low_pass_hz);
}

TEST(AcousticPaths, PlainSightIsUntouched) {
    BlockWorld world;
    CarveRooms(world);
    const AcousticPath path = SolveOne(world, kListener, {6.5f, 2.5f, 8.5f});
    EXPECT_EQ(path.gain, 1.0f);
    EXPECT_EQ(path.low_pass_hz, kOpenLowPassHz);
    EXPECT_EQ(path.visible, 1.0f);
}

TEST(AcousticPaths, ThickerWallsAreNeverLouder) {
    float previous = 1.0f;
    for (int thickness = 1; thickness <= 4; ++thickness) {
        BlockWorld world;
        world.Set({{0, 1, 0}, {18, 6, 12}});
        world.Set({{8, 1, 0}, {8 + thickness, 6, 12}, 1});
        const float gain = SolveOne(world, kListener, kSource).gain;
        EXPECT_LT(gain, previous) << thickness;
        previous = gain;
    }
}

TEST(AcousticPaths, WalkingPastACornerHasNoJump) {
    BlockWorld world;
    CarveRooms(world);
    world.Set(kDoor);
    const auto grid = Build(world, kListener);
    AcousticPathSolver solver;
    float previous = -1.0f;
    for (float z = 1.5f; z < 11.0f; z += 0.1f) {
        AcousticPath path;
        const AcousticPathSource sources[]{{{13.5f, 2.5f, z}, 0.3f}};
        solver.Solve(*grid, {}, kListener, sources, {&path, 1});
        const float level = Level(path);
        if (previous != -1.0f) {
            EXPECT_LT(std::abs(level - previous), 6.0f) << z;
        }
        previous = level;
    }
}

TEST(AcousticPaths, WorkIsBoundedInTheWorstTerrain) {
    // Wide open ground around a sealed box, with every source inside the box.
    BlockWorld world(0);
    world.Set({{10, 0, 10}, {20, 10, 20}, 1});
    world.Set({{12, 2, 12}, {18, 8, 18}});
    const auto grid = Build(world, kListener);
    std::vector<AcousticPathSource> sources(200, {{15.0f, 5.0f, 15.0f}, 0.5f});
    std::vector<AcousticPath> paths(sources.size());
    AcousticPathSolver solver;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(solver.Solve(*grid, {}, kListener, sources, paths), AcousticPathSolver::kMaxSources);
    const std::chrono::duration<double, std::milli> spent =
        std::chrono::steady_clock::now() - start;
    std::cout << "[ measured ] worst-case path update " << spent.count() << " ms, "
              << solver.last_work().visits << " cells\n";
    EXPECT_LE(solver.last_work().visits, AcousticPathSolver::kMaxVisits + 1);
    EXPECT_LE(solver.last_work().rays,
              AcousticPathSolver::kMaxSources * (AcousticPathSolver::kSightRays + 128));
}

TEST(AcousticPaths, BadPositionsStayFinite) {
    BlockWorld world;
    CarveRooms(world);
    const auto grid = Build(world, kListener);
    constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
    constexpr float kHuge = std::numeric_limits<float>::infinity();
    const AcousticPathSource sources[]{{{kNan, 0, 0}, 0.3f},
                                       {{kHuge, 0, 0}, 0.3f},
                                       {{1e9f, 0, 0}, 0.3f},
                                       {kListener, 0.0f},
                                       {{9.0f, 2.5f, 5.5f}, 0.0f}};
    std::array<AcousticPath, 5> paths;
    AcousticPathSolver solver;
    solver.Solve(*grid, {}, kListener, sources, paths);
    for (const AcousticPath& path : paths) {
        EXPECT_TRUE(std::isfinite(path.gain) && path.gain >= 0.0f && path.gain <= 1.0f);
        EXPECT_TRUE(std::isfinite(path.low_pass_hz) && std::isfinite(path.reverb_send));
    }
}

TEST(AcousticPaths, MaterialsAndSpaceSetTheDecay) {
    const auto table = AcousticMaterialTable::LoadFile(LUMINUMBRA_ACOUSTIC_MATERIALS);
    const AcousticSurfaces surfaces = MakeAcousticSurfaces(table);
    EXPECT_GT(surfaces[2].absorption[1], surfaces[1].absorption[1]);
    const auto measure = [&](std::uint8_t ground, const AcousticTest::Box& room) {
        BlockWorld world(ground);
        world.Set(room);
        const glm::vec3 middle = glm::vec3(room.low + room.high) * 0.5f;
        return MeasureEnclosure(*Build(world, middle), surfaces, middle);
    };
    const AcousticEnclosure cave = measure(1, {{0, 0, 0}, {12, 6, 12}});
    const AcousticEnclosure burrow = measure(2, {{0, 0, 0}, {12, 6, 12}});
    const AcousticEnclosure cavern = measure(1, {{0, 0, 0}, {30, 16, 30}});
    EXPECT_EQ(cave.openness, 0.0f);
    EXPECT_GT(cave.rt60[1], 3.0f * burrow.rt60[1]);
    EXPECT_GT(cavern.rt60[1], 1.5f * cave.rt60[1]);
}

TEST(AcousticWorldLink, NewWorldReplacesTheOldWalls) {
    const auto link = std::make_shared<AcousticWorldLink>();
    const auto terrain = AcousticWorldLink::Terrain(link);
    AcousticGridBuilder builder;
    const auto settle = [&] {
        std::shared_ptr<const AcousticGrid> grid;
        while (auto next = builder.Update(kListener, *terrain, AcousticGrid::kBricks))
            grid = std::move(next);
        return grid;
    };
    const auto bricks = [](const AcousticGrid& grid) {
        return std::ranges::count_if(grid.bricks,
                                     [](const auto& brick) { return brick != nullptr; });
    };

    auto first = std::make_shared<int>(1);
    link->Attach(first, std::make_unique<BlockWorld>());
    EXPECT_TRUE(link->AttachedTo(first));
    auto grid = settle();
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(bricks(*grid), static_cast<std::ptrdiff_t>(AcousticGrid::kBricks));

    // The world is gone before anyone detached it. The link must not read its terrain,
    // and the walls stay as they were last heard.
    first.reset();
    EXPECT_EQ(terrain->Revision({0, 0, 0}), std::nullopt);
    EXPECT_EQ(settle(), nullptr);

    // Nothing of it is heard in the next world, even where that has not loaded.
    link->Detach();
    grid = settle();
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(bricks(*grid), 0);
    link->Detach();
    EXPECT_EQ(settle(), nullptr);

    // The same revisions in another world are other walls.
    const auto second = std::make_shared<int>(2);
    link->Attach(second, std::make_unique<BlockWorld>(std::uint8_t{2}));
    grid = settle();
    ASSERT_NE(grid, nullptr);
    const auto third = std::make_shared<int>(3);
    EXPECT_FALSE(link->AttachedTo(third));
    link->Attach(third, std::make_unique<BlockWorld>(std::uint8_t{3}));
    grid = settle();
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(grid->bricks[0], nullptr);
    EXPECT_EQ(grid->bricks[0]->cells[0], 3);
}

} // namespace
} // namespace Luminumbra::Client::Audio
