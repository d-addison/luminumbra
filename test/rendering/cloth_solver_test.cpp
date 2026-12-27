#include "../support/AllocationScope.h"
#include "luminumbra_client/rendering/cloth/ClothSolver.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

#include <glm/geometric.hpp>

namespace {
using namespace Luminumbra::Rendering::Cloth;
using Vec = glm::vec3;
constexpr std::uint32_t kColumns = 48;
constexpr std::uint32_t kRows = 14;
constexpr int kRate = Solver::kRate;

// Regression workload only. The engine consumes an arbitrary graph with authored winding.
Pattern Tube() {
    Pattern p;
    p.vertices = kColumns * kRows;
    p.inertia = 0.4f;
    p.strain_limit = 0.025f;
    p.material = {1, 2e-8f, 7e-7f, 4e-5f, 1.5e-3f, 5.5f, 1, 1, 40, 0.38f};
    p.levels = {{8, 4, 4, true}, {24, 2, 0, false}};
    for (const float radius : {0.093f, 0.084f, 0.069f, 0.084f, 0.069f})
        p.capsules.push_back({"a", "b", {}, {}, radius});
    for (std::uint32_t row = 0; row < kRows; ++row) {
        const float t = static_cast<float>(row) / (kRows - 1);
        for (std::uint32_t col = 0; col < kColumns; ++col) {
            const float a = 2 * std::numbers::pi_v<float> * col / kColumns;
            const auto i = row * kColumns + col;
            p.points.push_back({{(0.16f + 0.13f * t) * std::sin(a),
                                 0.97f - 0.42f * t,
                                 (0.13f + 0.14f * t) * std::cos(a)},
                                t * 0.17f,
                                i});
            p.bindings.push_back({i, {i, i, i}, {1, 0, 0}});
            if (row == 0)
                p.pins.push_back({i, 1});
            if (row > 1)
                p.tethers.push_back({col, i});
            const auto right = row * kColumns + (col + 1) % kColumns;
            p.edges.push_back({i, right});
            p.bends.push_back({i, right, row * kColumns + (col + 2) % kColumns});
            if (row + 1 < kRows) {
                p.edges.push_back({i, i + kColumns});
                p.shears.push_back({i, right + kColumns});
                p.shears.push_back({right, i + kColumns});
                p.triangles.push_back({i, i + kColumns, right});
                p.triangles.push_back({right, i + kColumns, right + kColumns});
            }
            if (row + 2 < kRows)
                p.bends.push_back({i, i + kColumns, i + 2 * kColumns});
        }
    }
    return p;
}

struct Motion {
    Frame frame;
    std::array<Vec, kColumns * kRows> skin{};
    std::array<Segment, 5> body{};

    Motion(const Pattern& p, int tick, Vec origin = {}) {
        const double phase = 2 * std::numbers::pi * 1.25 * tick / kRate;
        const float swing = static_cast<float>(std::sin(phase));
        origin +=
            Vec(0.055f * swing, 0.012f * static_cast<float>(std::sin(2 * phase)), 0.12f * swing);
        for (std::size_t i = 0; i < skin.size(); ++i)
            skin[i] = p.points[i].rest + origin;
        body[0] = {origin + Vec(-0.07f, 0.86f, 0), origin + Vec(0.07f, 0.86f, 0)};
        std::size_t index = 1;
        for (float side : {-1.0f, 1.0f}) {
            const Vec hip = origin + Vec(side * 0.092f, 0.844f, 0);
            const Vec knee =
                origin + Vec(side * 0.11f, 0.46f + 0.04f * swing * swing, side * 0.19f * swing);
            const Vec ankle = origin + Vec(side * 0.12f, 0.08f, side * 0.13f * swing - 0.05f);
            body[index++] = {hip, knee};
            body[index++] = {knee, ankle};
        }
        frame.wind.x = 0.8f * swing;
        frame.floor = 0;
    }

    Result step(Solver& solver) const {
        return solver.step(frame, skin, body);
    }
};

float Peak(std::span<const Vec> values) {
    float peak = 0;
    for (const auto& v : values) {
        const float speed = glm::length(v);
        if (!std::isfinite(speed))
            return std::numeric_limits<float>::infinity();
        peak = std::max(peak, speed);
    }
    return peak;
}

float Stretch(const Pattern& p, const Solver& solver) {
    float worst = 0;
    const auto x = solver.positions();
    for (const auto* edges : {&p.edges, &p.shears}) {
        for (const auto& [a, b] : *edges) {
            const auto rest = glm::distance(p.points[a].rest, p.points[b].rest);
            worst = std::max(worst, glm::distance(x[a], x[b]) / rest - 1);
        }
    }
    return worst;
}

float Depth(const Pattern& p, const Solver& solver, const Motion& pose) {
    float depth = 0;
    for (const auto x : solver.positions()) {
        depth = std::max(depth, -x.y);
        for (std::size_t i = 0; i < pose.body.size(); ++i) {
            const auto [a, b] = pose.body[i];
            const auto axis = b - a;
            const float parameter = glm::dot(x - a, axis) / std::max(glm::dot(axis, axis), 1e-18f);
            const Vec center = a + axis * std::clamp(parameter, 0.0f, 1.0f);
            depth = std::max(depth, p.capsules[i].radius - glm::distance(center, x));
        }
    }
    return depth;
}

bool Identical(std::span<const Vec> a, std::span<const Vec> b) {
    return !a.empty() && a.size() == b.size() && !std::memcmp(a.data(), b.data(), a.size_bytes());
}

TEST(ClothForces, PartialPinsAndWetMassAffectAnOpenSurfaceWithoutASkeleton) {
    Pattern p;
    p.vertices = 3;
    p.material.air_drag = 2;
    p.material.wetness_factor = 1;
    p.points = {{{0, 0, 0}, 1, 0}, {{1, 0, 0}, 1, 1}, {{0, 1, 0}, 1, 2}};
    p.edges = {{0, 1}, {0, 2}, {1, 2}};
    p.triangles = {{0, 1, 2}};
    p.pins = {{0, 1}, {1, 0.5f}};
    p.bindings = {{2, {0, 1, 2}, {0.25f, 0.25f, 0.5f}}};
    p.levels = {{20, 1, 0, true}};
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;
    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};
    Frame frame;
    frame.gravity = {};
    frame.wind = {0, 0, 10};
    Solver dry(asset), wet(asset), falling(asset);
    ASSERT_EQ(dry.step(frame, skin, {}), Result::Simulated);
    EXPECT_EQ(dry.positions()[0], skin[0]);
    EXPECT_GT(dry.positions()[1].z, 0);
    EXPECT_GT(dry.positions()[2].z, dry.positions()[1].z);
    std::array<Vec, 1> offsets{};
    ASSERT_TRUE(dry.displacements(offsets));
    EXPECT_NEAR(
        offsets.front().z, 0.25f * dry.positions()[1].z + 0.5f * dry.positions()[2].z, 1e-7f);
    frame.wetness = 1;
    ASSERT_EQ(wet.step(frame, skin, {}), Result::Simulated);
    EXPECT_GT(wet.positions()[2].z, 0);
    EXPECT_LT(wet.positions()[2].z, dry.positions()[2].z);
    frame.wind = {};
    frame.gravity = {0, 0, -10};
    ASSERT_EQ(falling.step(frame, skin, {}), Result::Simulated);
    EXPECT_LT(falling.positions()[2].z, 0);
}

TEST(ClothForces, BendDampingResistsFoldingAndPreservesTranslation) {
    Pattern p;
    p.vertices = 3;
    p.points = {{{-1, 0, 0}, 1, 0}, {{0, 1, 0}, 1, 1}, {{1, 0, 0}, 1, 2}};
    p.edges = {{0, 2}};
    p.bends = {{0, 1, 2}};
    p.triangles = {{0, 1, 2}};
    p.bindings = {{1, {0, 1, 2}, {0, 1, 0}}};
    p.levels = {{20, 1, 0, true}};
    p.material.bend = 4.0f / (kRate * kRate);
    p.material.damping = 0.5f * kRate;
    std::string error;
    const auto free_asset = Asset::Create(p, error);
    ASSERT_TRUE(free_asset) << error;
    p.pins = {{0, 1}, {2, 1}};
    const auto pinned_asset = Asset::Create(p, error);
    ASSERT_TRUE(pinned_asset) << error;

    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};
    Solver falling(free_asset), folding(pinned_asset);
    Frame frame;
    frame.gravity = {};
    ASSERT_EQ(falling.step(frame, skin, {}), Result::Simulated);
    ASSERT_EQ(folding.step(frame, skin, {}), Result::Simulated);
    frame.gravity.y = -9;
    ASSERT_EQ(falling.step(frame, skin, {}), Result::Simulated);
    ASSERT_EQ(folding.step(frame, skin, {}), Result::Simulated);

    // Uniform motion sees only the predictor's drag. With fixed ends the midpoint
    // also sees stiffness 4 / bend and one local damping term in the implicit solve.
    constexpr float h = 1.0f / kRate;
    const float drag = h * p.material.damping;
    const float drop = -frame.gravity.y * h * h / (1 + drag);
    for (std::size_t i = 0; i < skin.size(); ++i)
        EXPECT_NEAR(skin[i].y - falling.positions()[i].y, drop, 1e-6f);
    const float folded = drop / (1 + 4 * h * h / p.material.bend + drag);
    EXPECT_NEAR(skin[1].y - folding.positions()[1].y, folded, 1e-6f);
}

class ClothSolver : public testing::Test {
protected:
    void SetUp() override {
        std::string error;
        asset = Asset::Create(Tube(), error);
        ASSERT_TRUE(asset) << error;
    }
    Asset::Ptr asset;
};

TEST_F(ClothSolver, RestMotionStopAndTeleport) {
    const auto& p = asset->data();
    const Motion rest(p, 0);
    Solver solver(asset), replay(asset);
    float excess = 0, depth = 0, idle = 0, fast = 0, travel = 0;
    const auto observe = [&](const Motion& pose) {
        depth = std::max(depth, Depth(p, solver, pose));
        for (std::size_t i = 0; i < p.points.size(); ++i) {
            const float offset = glm::distance(solver.positions()[i], pose.skin[i]);
            excess = std::max(excess, offset - p.points[i].excursion);
        }
    };
    for (int tick = 1; tick <= 3 * kRate; ++tick) {
        ASSERT_EQ(rest.step(solver), Result::Simulated);
        ASSERT_EQ(rest.step(replay), Result::Simulated);
        observe(rest);
        if (tick > 2 * kRate)
            idle = std::max(idle, Stretch(p, solver));
    }
    EXPECT_LT(idle, 0.03f);
    for (int tick = 1; tick <= 4 * kRate; ++tick) {
        const Motion pose(p, tick);
        ASSERT_EQ(pose.step(solver), Result::Simulated);
        ASSERT_EQ(pose.step(replay), Result::Simulated);
        observe(pose);
        ASSERT_TRUE(Identical(solver.positions(), replay.positions())) << tick;
        ASSERT_TRUE(Identical(solver.normals(), replay.normals())) << tick;
        ASSERT_TRUE(Identical(solver.velocities(), replay.velocities())) << tick;
        fast = std::max(fast, Stretch(p, solver));
        travel = std::max(travel, glm::distance(solver.positions().back(), pose.skin.back()));
    }
    EXPECT_GT(travel, 0.01f);
    int last_moving = 0;
    for (int tick = 1; tick <= 5 * kRate / 2; ++tick) {
        ASSERT_EQ(rest.step(solver), Result::Simulated);
        ASSERT_EQ(rest.step(replay), Result::Simulated);
        ASSERT_TRUE(Identical(solver.positions(), replay.positions())) << tick;
        ASSERT_TRUE(Identical(solver.normals(), replay.normals())) << tick;
        ASSERT_TRUE(Identical(solver.velocities(), replay.velocities())) << tick;
        observe(rest);
        fast = std::max(fast, Stretch(p, solver));
        if (Peak(solver.velocities()) > 0.03f)
            last_moving = tick;
    }
    EXPECT_LT(fast, 0.08f);
    EXPECT_LT(last_moving, 2 * kRate);

    const Motion jump(p, 0, {37, 0, -12});
    float speed = 0, stretch = 0;
    for (int tick = 0; tick < kRate; ++tick) {
        ASSERT_EQ(jump.step(solver), Result::Simulated);
        observe(jump);
        speed = std::max(speed, Peak(solver.velocities()));
        stretch = std::max(stretch, Stretch(p, solver));
    }
    EXPECT_LT(speed, 2);
    EXPECT_LT(stretch, 0.08f);
    EXPECT_LT(excess, 1e-6f);
    EXPECT_LE(depth, 0.002f);
    std::cout << "Rest strain " << idle << ", moving strain " << fast << ", travel " << travel
              << " m, last moving tick " << last_moving << ", jump speed " << speed
              << " m/s, jump strain " << stretch << ", excess " << excess << " m, depth " << depth
              << " m\n";
}

TEST_F(ClothSolver, ProjectsRaisedLimbAndGround) {
    const auto& p = asset->data();
    Motion lunge(p, 0);
    lunge.body[1].b = {0.11f, 0.53f, 0.20f};
    Solver solver(asset);
    ASSERT_GT(Depth(p, solver, lunge), 0.01f);
    ASSERT_EQ(lunge.step(solver), Result::Simulated);
    EXPECT_LE(Depth(p, solver, lunge), 0.002f);
    const Motion low(p, 0, {0, -0.56f, 0});
    ASSERT_LT(low.skin.back().y, 0);
    ASSERT_EQ(low.step(solver), Result::Simulated);
    EXPECT_LE(Depth(p, solver, low), 0.002f);
}

TEST_F(ClothSolver, FiniteEnduranceAndSingleThreadBudget) {
    using Clock = std::chrono::steady_clock;
    const auto& p = asset->data();
    ASSERT_EQ(p.points.size(), 672u);
    for (std::size_t level = 0; level < p.levels.size(); ++level) {
        Solver solver(asset);
        const int frames = level == 0 ? 10000 : 1000;
        float depth = 0;
        double elapsed = 0;
        for (int tick = 0; tick < frames; ++tick) {
            Motion pose(p, tick);
            pose.frame.distance = level == 0 ? 0 : p.levels[level - 1].distance;
            const auto start = Clock::now();
            const auto result = pose.step(solver);
            elapsed += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            ASSERT_EQ(result, Result::Simulated) << tick;
            ASSERT_TRUE(std::isfinite(Peak(solver.positions()) + Peak(solver.velocities()) +
                                      Peak(solver.normals())))
                << tick;
            depth = std::max(depth, Depth(p, solver, pose));
        }
        EXPECT_LE(depth, 0.002f);
        EXPECT_NEAR(Peak(solver.normals()), 1.0f, 1e-5f);
        std::cout << p.points.size() << " points, " << p.capsules.size() << " moving capsules, L"
                  << level << ", " << frames << " frames, one thread, " << elapsed / frames
                  << " ms/frame, maximum depth " << depth * 1000 << " mm\n";
    }
}

TEST_F(ClothSolver, NoFrameAllocationsIncludingResetAndLodChanges) {
    const auto& p = asset->data();
    Solver solver(asset);
    std::vector<Vec> offsets(p.bindings.size());
    for (int tick = 0; tick < 128; ++tick) {
        Motion pose(p, tick);
        pose.frame.distance = tick % 2 ? 10.0f : 0.0f;
        pose.frame.teleport = tick == 64;
        std::size_t calls = 0;
        bool ok = false;
        {
            const Luminumbra::TestSupport::AllocationScope scope;
            ok = pose.step(solver) == Result::Simulated && solver.displacements(offsets);
            calls = scope.calls();
        }
        ASSERT_TRUE(ok);
        ASSERT_EQ(calls, 0u);
    }
    EXPECT_GT(Peak(offsets), 0);
}

TEST_F(ClothSolver, CullingFreezesFarBypassesAndTeleportMatchesFreshFit) {
    const auto& p = asset->data();
    Solver solver(asset), initial(asset);
    Motion pose(p, 0);
    ASSERT_EQ(pose.step(solver), Result::Simulated);
    pose = Motion(p, 1);
    ASSERT_EQ(pose.step(solver), Result::Simulated);
    const std::vector<Vec> saved(solver.positions().begin(), solver.positions().end());
    const std::vector<Vec> speeds(solver.velocities().begin(), solver.velocities().end());
    ASSERT_GT(Peak(speeds), 0);
    pose.frame.visible = false;
    EXPECT_EQ(solver.step(pose.frame, {}, {}), Result::Frozen);
    EXPECT_TRUE(Identical(saved, solver.positions()));
    EXPECT_TRUE(Identical(speeds, solver.velocities()));
    pose.frame.visible = true;
    pose.frame.distance = p.levels.back().distance;
    EXPECT_EQ(solver.step(pose.frame, {}, {}), Result::Skinned);
    EXPECT_TRUE(Identical(saved, solver.positions()));
    EXPECT_TRUE(Identical(speeds, solver.velocities()));
    std::vector<Vec> offsets(p.bindings.size());
    EXPECT_FALSE(solver.displacements(offsets));
    pose = Motion(p, 5);
    ASSERT_EQ(pose.step(solver), Result::Simulated);
    ASSERT_EQ(pose.step(initial), Result::Simulated);
    EXPECT_TRUE(Identical(solver.positions(), initial.positions()));
    pose = Motion(p, 6);
    ASSERT_EQ(pose.step(solver), Result::Simulated);
    pose.frame.teleport = true;
    ASSERT_EQ(pose.step(solver), Result::Simulated);
    Solver fresh(asset);
    ASSERT_EQ(pose.step(fresh), Result::Simulated);
    EXPECT_TRUE(Identical(solver.positions(), fresh.positions()));
    EXPECT_EQ(Peak(solver.velocities()), 0);
}

TEST_F(ClothSolver, InvalidFrameCannotPoisonTheNextSolve) {
    const auto& p = asset->data();
    Solver solver(asset);
    Motion pose(p, 0);
    ASSERT_EQ(pose.step(solver), Result::Simulated);
    EXPECT_EQ(solver.step(pose.frame, {}, pose.body), Result::Invalid);
    EXPECT_EQ(solver.step(pose.frame, pose.skin, {}), Result::Invalid);
    pose.frame.wind.z = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(pose.step(solver), Result::Invalid);
    pose = Motion(p, 1);
    pose.skin.back().x = std::numeric_limits<float>::infinity();
    EXPECT_EQ(pose.step(solver), Result::Invalid);
    pose = Motion(p, 1);
    pose.body.front().a.y = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(pose.step(solver), Result::Invalid);
    pose = Motion(p, 1);
    ASSERT_EQ(pose.step(solver), Result::Simulated);
    EXPECT_TRUE(std::isfinite(Peak(solver.positions())));
}
} // namespace
