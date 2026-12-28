#include "../support/AllocationScope.h"
#include "luminumbra_client/rendering/cloth/ClothSolver.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <numbers>
#include <string>
#include <utility>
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

// Reusable minimal triangle pattern for isolated contact, floor, culling and recovery regressions.
Pattern MinimalTriangle(float excursion,
                        std::initializer_list<float> capsule_radii = {},
                        std::uint32_t substeps = 1) {
    Pattern p;
    p.vertices = 3;
    p.inertia = 1.0f;
    p.teleport = 0.5f;
    p.material.weight = 1.0f;
    p.material.stretch = 0.0f;
    p.material.compression = 0.0f;
    p.material.damping = 0.0f;
    p.material.recovery = 0.0f;
    p.material.friction = 0.0f;
    p.points = {
        {{0, 0, 0}, excursion, 0}, {{0, 0.2f, 0}, excursion, 1}, {{0, 0, 0.2f}, excursion, 2}};
    p.edges = {{0, 1}, {0, 2}, {1, 2}};
    p.triangles = {{0, 1, 2}};
    p.bindings = {{0, {0, 1, 2}, {1, 0, 0}}};
    p.levels = {{20.0f, substeps, 0, true}};
    for (const float radius : capsule_radii)
        p.capsules.push_back({"a", "b", {}, {}, radius});
    return p;
}

float SegmentDistanceToPoint(Vec point, Vec a, Vec b) {
    const Vec axis = b - a;
    const float len_sq = glm::dot(axis, axis);
    const float t =
        len_sq > 1e-18f ? std::clamp(glm::dot(point - a, axis) / len_sq, 0.0f, 1.0f) : 0.0f;
    return glm::distance(point, a + axis * t);
}

TEST(ClothContacts, SweptSphereDoesNotTunnelThroughPoint) {
    // 20 mm radius sphere sweeps from -30 mm to +30 mm across stationary point 0 in one substep.
    Pattern p = MinimalTriangle(0.25f, {0.02f}, 1);
    p.points[1].rest = {0, 0.25f, 0};
    p.points[2].rest = {0, 0.25f, 0.25f};
    p.pins = {{1, 1.0f}, {2, 1.0f}};
    p.edges = {{1, 2}}; // Isolate point 0 from edge pull.
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;

    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};
    Frame frame;
    frame.gravity = {};

    // Forward sweep (-X to +X): point 0 must finish on the +X side of the sphere.
    {
        Solver solver(asset);
        const std::array start_body{Segment{{-0.03f, 0, 0}, {-0.03f, 0, 0}}};
        const std::array end_body{Segment{{0.03f, 0, 0}, {0.03f, 0, 0}}};
        ASSERT_EQ(solver.step(frame, skin, start_body), Result::Simulated);
        ASSERT_EQ(solver.step(frame, skin, end_body), Result::Simulated);
        const Vec finished = solver.positions()[0];
        EXPECT_GE(finished.x, 0.03f + 0.02f - Solver::kContactTolerance);
        EXPECT_GE(glm::distance(finished, Vec{0.03f, 0, 0}), 0.02f - Solver::kContactTolerance);
    }

    // Reverse sweep (+X to -X): point 0 must finish on the -X side of the sphere.
    {
        Solver solver(asset);
        const std::array start_body{Segment{{0.03f, 0, 0}, {0.03f, 0, 0}}};
        const std::array end_body{Segment{{-0.03f, 0, 0}, {-0.03f, 0, 0}}};
        ASSERT_EQ(solver.step(frame, skin, start_body), Result::Simulated);
        ASSERT_EQ(solver.step(frame, skin, end_body), Result::Simulated);
        const Vec finished = solver.positions()[0];
        EXPECT_LE(finished.x, -0.03f - 0.02f + Solver::kContactTolerance);
        EXPECT_GE(glm::distance(finished, Vec{-0.03f, 0, 0}), 0.02f - Solver::kContactTolerance);
    }

    // Swept rotating capsule crossing a stationary point must also keep it on the swept side.
    {
        Solver solver(asset);
        const std::array start_body{Segment{{0, -0.15f, 0}, {0, 0.15f, -0.08f}}};
        const std::array end_body{Segment{{0, -0.15f, 0}, {0, 0.15f, 0.08f}}};
        ASSERT_EQ(solver.step(frame, skin, start_body), Result::Simulated);
        ASSERT_EQ(solver.step(frame, skin, end_body), Result::Simulated);
        const Vec finished = solver.positions()[0];
        EXPECT_GT(finished.z, 0.04f);
        EXPECT_GE(SegmentDistanceToPoint(finished, end_body[0].a, end_body[0].b),
                  0.02f - Solver::kContactTolerance);
    }
}

TEST(ClothContacts, SweptSphereDoesNotTunnelThroughEdge) {
    // Structural edge (0, 1) spans y = [-0.08, +0.08] at x = 0. Both endpoints stay well
    // outside a 20 mm sphere sweeping along X from -30 mm to +30 mm in one substep.
    Pattern p = MinimalTriangle(0.25f, {0.02f}, 1);
    p.points[0].rest = {0, -0.08f, 0};
    p.points[1].rest = {0, 0.08f, 0};
    p.points[2].rest = {0, 0, 0.25f};
    p.edges = {{0, 1}};
    p.pins = {{2, 1.0f}};
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;

    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};
    Frame frame;
    frame.gravity = {};

    // Swept crossing: edge midpoint must be carried onto the +X side of the sphere.
    Solver solver(asset);
    const std::array start_body{Segment{{-0.03f, 0, 0}, {-0.03f, 0, 0}}};
    const std::array end_body{Segment{{0.03f, 0, 0}, {0.03f, 0, 0}}};
    ASSERT_EQ(solver.step(frame, skin, start_body), Result::Simulated);
    ASSERT_EQ(solver.step(frame, skin, end_body), Result::Simulated);
    const Vec a = solver.positions()[0];
    const Vec b = solver.positions()[1];
    const Vec midpoint = 0.5f * (a + b);
    EXPECT_GE(midpoint.x, 0.03f + 0.02f - Solver::kContactTolerance);
    EXPECT_GE(SegmentDistanceToPoint({0.03f, 0, 0}, a, b), 0.02f - Solver::kContactTolerance);

    // Static penetration: sphere centred directly on the edge midpoint must clear the edge.
    Solver static_solver(asset);
    const std::array overlap_body{Segment{{0.005f, 0, 0}, {0.005f, 0, 0}}};
    ASSERT_EQ(static_solver.step(frame, skin, overlap_body), Result::Simulated);
    EXPECT_GE(SegmentDistanceToPoint(
                  {0.005f, 0, 0}, static_solver.positions()[0], static_solver.positions()[1]),
              0.02f - Solver::kContactTolerance);
}

TEST(ClothContacts, OverlappingCapsulesResolveWithoutDeepPenetrationInBothOrders) {
    // Two 100 mm spheres centred at +-60 mm on X overlap at the origin; 80 mm perpendicular
    // displacement clears both. Verify both capsule orders and deterministic escape.
    Pattern p = MinimalTriangle(0.25f, {0.10f, 0.10f}, 1);
    p.points[1].rest = {0, 0.40f, 0};
    p.points[2].rest = {0, 0.40f, 0.40f};
    p.edges = {{1, 2}};
    p.pins = {{1, 1.0f}, {2, 1.0f}};
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;

    const Segment left{{-0.06f, 0, 0}, {-0.06f, 0, 0}};
    const Segment right{{0.06f, 0, 0}, {0.06f, 0, 0}};
    const std::array order_ab{left, right};
    const std::array order_ba{right, left};
    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};
    Frame frame;
    frame.gravity = {};

    Solver solver_ab(asset), solver_ba(asset);
    ASSERT_EQ(solver_ab.step(frame, skin, order_ab), Result::Simulated);
    ASSERT_EQ(solver_ba.step(frame, skin, order_ba), Result::Simulated);

    const Vec pos_ab = solver_ab.positions()[0];
    const Vec pos_ba = solver_ba.positions()[0];
    for (const Vec pos : {pos_ab, pos_ba}) {
        EXPECT_GE(glm::distance(pos, left.a), 0.10f - Solver::kContactTolerance);
        EXPECT_GE(glm::distance(pos, right.a), 0.10f - Solver::kContactTolerance);
        EXPECT_NEAR(std::hypot(pos.y, pos.z), 0.08f, 1e-3f);
    }
    EXPECT_TRUE(Identical(solver_ab.positions(), solver_ba.positions()));

    // Asymmetric start inside only one sphere whose naive push lands in the other must also clear.
    std::array asymmetric_skin = skin;
    asymmetric_skin[0] = {-0.05f, 0, 0};
    Solver asym_ab(asset), asym_ba(asset);
    ASSERT_EQ(asym_ab.step(frame, asymmetric_skin, order_ab), Result::Simulated);
    ASSERT_EQ(asym_ba.step(frame, asymmetric_skin, order_ba), Result::Simulated);
    for (const Vec pos : {asym_ab.positions()[0], asym_ba.positions()[0]}) {
        EXPECT_GE(glm::distance(pos, left.a), 0.10f - Solver::kContactTolerance);
        EXPECT_GE(glm::distance(pos, right.a), 0.10f - Solver::kContactTolerance);
    }
}

TEST(ClothContacts, ReturningFromCullingRefitsWithoutArtificialVelocity) {
    // Full inertia, 1 substep, 100 mm excursion and 300 mm hidden travel (< 500 mm teleport).
    Pattern p = MinimalTriangle(0.10f, {}, 1);
    p.material.air_drag = 1.0f;
    p.pins = {{0, 1.0f}};
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;

    Solver solver(asset);
    Frame frame;
    frame.gravity = {};
    const std::array origin_skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};
    ASSERT_EQ(solver.step(frame, origin_skin, {}), Result::Simulated);
    EXPECT_TRUE(solver.refitted());

    // Induce real motion before culling so velocities are nonzero.
    frame.wind = {0, 0, 5.0f};
    const std::array moved_skin{origin_skin[0] + Vec{0.02f, 0, 0},
                                origin_skin[1] + Vec{0.02f, 0, 0},
                                origin_skin[2] + Vec{0.02f, 0, 0}};
    ASSERT_EQ(solver.step(frame, moved_skin, {}), Result::Simulated);
    EXPECT_FALSE(solver.refitted());
    ASSERT_GT(Peak(solver.velocities()), 0.0f);
    const std::vector<Vec> frozen_pos(solver.positions().begin(), solver.positions().end());
    const std::vector<Vec> frozen_vel(solver.velocities().begin(), solver.velocities().end());

    // Freeze without an intervening out-of-range Skinned step.
    frame.visible = false;
    ASSERT_EQ(solver.step(frame, {}, {}), Result::Frozen);
    EXPECT_FALSE(solver.refitted());
    EXPECT_TRUE(Identical(frozen_pos, solver.positions()));
    EXPECT_TRUE(Identical(frozen_vel, solver.velocities()));

    // Return visible 300 mm away (below the 500 mm teleport threshold).
    frame.visible = true;
    frame.wind = {};
    const std::array reentry_skin{moved_skin[0] + Vec{0.30f, 0, 0},
                                  moved_skin[1] + Vec{0.30f, 0, 0},
                                  moved_skin[2] + Vec{0.30f, 0, 0}};
    ASSERT_EQ(solver.step(frame, reentry_skin, {}), Result::Simulated);
    EXPECT_TRUE(solver.refitted());
    EXPECT_EQ(Peak(solver.velocities()), 0.0f);

    Solver fresh(asset);
    ASSERT_EQ(fresh.step(frame, reentry_skin, {}), Result::Simulated);
    EXPECT_TRUE(Identical(solver.positions(), fresh.positions()));

    // The following normal tick resumes simulation without refitting.
    ASSERT_EQ(solver.step(frame, reentry_skin, {}), Result::Simulated);
    EXPECT_FALSE(solver.refitted());
}

TEST(ClothContacts, FloorClearanceWinsOverExcursionClampWhenFeasible) {
    // Target 60 mm below ground, 100 mm excursion and 100 mm lateral displacement.
    // Both floor (y >= 0) and excursion (|x - target| <= 0.10) hold simultaneously with
    // lateral radius sqrt(0.10^2 - 0.06^2) = 0.08 m.
    Pattern p = MinimalTriangle(0.10f, {}, 1);
    p.points[0].rest = {0, -0.06f, 0};
    p.points[1].rest = {0, 0.30f, 0};
    p.points[2].rest = {0, 0.30f, 0.30f};
    p.edges = {{1, 2}};
    p.pins = {{1, 1.0f}, {2, 1.0f}};
    p.material.air_drag = 1.0f;
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;

    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};
    Frame frame;
    frame.gravity = {};
    frame.floor = 0.0f;
    // Drive point 0 laterally past 100 mm in one substep (h = 1/60, drag = 1 -> wind = 400 m/s
    // moves ~0.109 m in +X).
    frame.wind = {400.0f, 0, 0};

    Solver solver(asset);
    ASSERT_EQ(solver.step(frame, skin, {}), Result::Simulated);
    const Vec pos = solver.positions()[0];
    EXPECT_GE(pos.y, -1e-6f);
    EXPECT_LE(glm::distance(pos, skin[0]), 0.10f + 1e-6f);
    EXPECT_NEAR(pos.x, 0.08f, 1e-4f);

    // Exact boundary: target 100 mm below ground with 100 mm excursion must still reach y = 0.
    std::array boundary_skin = skin;
    boundary_skin[0] = {0, -0.10f, 0};
    Solver boundary(asset);
    ASSERT_EQ(boundary.step(frame, boundary_skin, {}), Result::Simulated);
    EXPECT_GE(boundary.positions()[0].y, -1e-6f);
    EXPECT_LE(glm::distance(boundary.positions()[0], boundary_skin[0]), 0.10f + 1e-6f);
    EXPECT_NEAR(boundary.positions()[0].x, 0.0f, 1e-4f);
}

// Resting contact as the static passes leave it: inside the radius by less than
// Solver::kContactTolerance.
constexpr float kRestingDepth = 5e-5f;

// Wind speed that moves a free point of unit weight by `distance` in one 1/60 s substep
// (air drag 1, no damping, no other force): distance = wind * h^2 / (1 + h).
float WindForDisplacement(float distance) {
    const float h = 1.0f / kRate;
    return distance * (1.0f + h) / (h * h);
}

// One fresh step of a one-substep pattern under `wind` with a single capsule.
std::vector<Vec>
StepWithCapsule(const Asset::Ptr& asset, std::span<const Vec> skin, Segment capsule, Vec wind) {
    Solver solver(asset);
    Frame frame;
    frame.gravity = {};
    frame.wind = wind;
    const std::array body{capsule};
    EXPECT_EQ(solver.step(frame, skin, body), Result::Simulated);
    return {solver.positions().begin(), solver.positions().end()};
}

TEST(ClothContacts, RestingPointKeepsTangentialMotionButCannotCrossThrough) {
    constexpr float radius = 0.02f;
    Pattern p = MinimalTriangle(0.25f, {radius}, 1);
    p.material.air_drag = 1.0f;
    p.points[1].rest = {0, 0.25f, 0};
    p.points[2].rest = {0, 0.25f, 0.25f};
    p.pins = {{1, 1.0f}, {2, 1.0f}};
    p.edges = {{1, 2}}; // Isolate point 0 from edge pull.
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;
    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};

    // Point 0 rests on top of the sphere, just inside its radius.
    const Vec centre{0, -(radius - kRestingDepth), 0};
    const Segment sphere{centre, centre};
    const Segment distant{{5, 5, 5}, {5, 5, 5}};

    // Sliding sideways ends outside the sphere. Nothing blocks that, so the step must survive.
    const Vec slide_wind{WindForDisplacement(0.005f), 0, 0};
    const Vec free_slide = StepWithCapsule(asset, skin, distant, slide_wind)[0];
    ASSERT_NEAR(free_slide.x, 0.005f, 1e-5f);
    const Vec slid = StepWithCapsule(asset, skin, sphere, slide_wind)[0];
    EXPECT_GE(slid.x, free_slide.x - Solver::kContactTolerance);
    EXPECT_GE(glm::distance(slid, centre), radius - Solver::kContactTolerance);

    // A step that ends beyond the far side of the sphere has crossed it and is still carried
    // back to the near side.
    const Vec through_wind{0, WindForDisplacement(-0.05f), 0};
    ASSERT_LT(StepWithCapsule(asset, skin, distant, through_wind)[0].y, centre.y - radius);
    const Vec crossed = StepWithCapsule(asset, skin, sphere, through_wind)[0];
    EXPECT_GT(crossed.y, centre.y);
    EXPECT_GE(glm::distance(crossed, centre), radius - Solver::kContactTolerance);
}

TEST(ClothContacts, RestingEdgeKeepsTangentialMotionButCannotCrossThrough) {
    constexpr float radius = 0.02f;
    // Structural edge (0, 1) spans y = [-0.08, 0.08] at x = 0 and rests against the -X side of
    // the sphere, just inside its radius. Both endpoints stay clear of the sphere.
    Pattern p = MinimalTriangle(0.25f, {radius}, 1);
    p.material.air_drag = 1.0f;
    p.points[0].rest = {0, -0.08f, 0};
    p.points[1].rest = {0, 0.08f, 0};
    p.points[2].rest = {0, 0, 0.25f};
    p.edges = {{0, 1}};
    p.pins = {{2, 1.0f}};
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;
    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};

    const Vec centre{-(radius - kRestingDepth), 0, 0};
    const Segment sphere{centre, centre};
    const Segment distant{{5, 5, 5}, {5, 5, 5}};
    const auto midpoint = [](const std::vector<Vec>& x) {
        return 0.5f * (x[0] + x[1]);
    };

    // Sliding along the surface carries the edge clear of the sphere and must survive the step.
    const Vec slide_wind{0, 0, WindForDisplacement(0.005f)};
    const Vec free_slide = midpoint(StepWithCapsule(asset, skin, distant, slide_wind));
    ASSERT_NEAR(free_slide.z, 0.005f, 1e-5f);
    const auto slid = StepWithCapsule(asset, skin, sphere, slide_wind);
    EXPECT_GE(midpoint(slid).z, free_slide.z - Solver::kContactTolerance);
    EXPECT_GE(SegmentDistanceToPoint(centre, slid[0], slid[1]), radius - Solver::kContactTolerance);

    // An edge carried beyond the far side of the sphere has crossed it.
    const Vec through_wind{WindForDisplacement(-0.05f), 0, 0};
    ASSERT_LT(midpoint(StepWithCapsule(asset, skin, distant, through_wind)).x, centre.x - radius);
    const auto crossed = StepWithCapsule(asset, skin, sphere, through_wind);
    EXPECT_GT(midpoint(crossed).x, centre.x);
    EXPECT_GE(SegmentDistanceToPoint(centre, crossed[0], crossed[1]),
              radius - Solver::kContactTolerance);
}

TEST(ClothContacts, FloorHoldsAfterTheLastEdgeContactPass) {
    // A free edge lies on the floor under a sphere that reaches 5 mm below it. The edge pass
    // pushes both endpoints down every outer pass and the point pass lifts them back, so the
    // last pass is an edge pass. The floor is the hard constraint and must hold afterwards.
    Pattern p = MinimalTriangle(0.25f, {0.02f}, 1);
    p.points[0].rest = {-0.08f, 0, 0};
    p.points[1].rest = {0.08f, 0, 0};
    p.points[2].rest = {0, 0, 0.25f};
    p.edges = {{0, 1}};
    p.pins = {{2, 1.0f}};
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;
    const std::array skin{p.points[0].rest, p.points[1].rest, p.points[2].rest};

    Frame frame;
    frame.gravity = {};
    frame.floor = 0.0f;
    const Vec centre{0, 0.015f, 0};
    const std::array body{Segment{centre, centre}};
    Solver solver(asset);
    ASSERT_EQ(solver.step(frame, skin, body), Result::Simulated);
    EXPECT_GE(solver.positions()[0].y, -1e-6f);
    EXPECT_GE(solver.positions()[1].y, -1e-6f);
}

TEST(ClothContacts, CoincidentStructuralLinksRecoverDeterministically) {
    // Nonzero-rest structural edge whose skinned endpoints coincide on a refit must recover
    // deterministically under equal (zero) forces when excursion allows.
    Pattern p = MinimalTriangle(0.30f, {}, 1);
    p.points[0].rest = {-0.10f, 0, 0};
    p.points[1].rest = {0.10f, 0, 0};
    p.points[2].rest = {0, 0.25f, 0};
    p.edges = {{0, 1}};
    p.pins = {{2, 1.0f}};
    p.material.compression = 0.0f;
    std::string error;
    const auto asset = Asset::Create(p, error);
    ASSERT_TRUE(asset) << error;

    const std::array coincident_skin{Vec{0, 0, 0}, Vec{0, 0, 0}, Vec{0, 0.25f, 0}};
    Frame frame;
    frame.gravity = {};

    Solver first(asset), second(asset);
    ASSERT_EQ(first.step(frame, coincident_skin, {}), Result::Simulated);
    ASSERT_EQ(second.step(frame, coincident_skin, {}), Result::Simulated);
    EXPECT_TRUE(Identical(first.positions(), second.positions()));
    EXPECT_NEAR(glm::distance(first.positions()[0], first.positions()[1]), 0.20f, 1e-4f);

    // When a link collapses during motion after being oriented along Z (90 degrees from rest X),
    // recovery must follow the previous nonzero direction (Z), not snap back to rest X.
    // Pin point 0 and move it onto stationary free point 1 with full inertia so x[0] == x[1]
    // right before projection while m_start[0] - m_start[1] points along Z.
    Pattern collapse_pattern = p;
    collapse_pattern.pins = {{0, 1.0f}, {2, 1.0f}};
    const auto collapse_asset = Asset::Create(collapse_pattern, error);
    ASSERT_TRUE(collapse_asset) << error;
    Solver collapse(collapse_asset);
    const std::array z_skin{Vec{0, 0, 0}, Vec{0, 0, 0.20f}, Vec{0, 0.25f, 0}};
    const std::array merged_skin{Vec{0, 0, 0.20f}, Vec{0, 0, 0.20f}, Vec{0, 0.25f, 0.20f}};
    ASSERT_EQ(collapse.step(frame, z_skin, {}), Result::Simulated);
    ASSERT_EQ(collapse.step(frame, merged_skin, {}), Result::Simulated);
    const Vec recovered = collapse.positions()[1] - collapse.positions()[0];
    EXPECT_NEAR(glm::length(recovered), 0.20f, 1e-4f);
    EXPECT_GT(recovered.z, 0.199f);
    EXPECT_LT(std::abs(recovered.x), 1e-4f);
}

TEST_F(ClothSolver, FixedTickAccumulatorMatchesAcrossUnevenRenderRates) {
    const auto& p = asset->data();
    const auto run_schedule = [&](std::span<const double> intervals) {
        Solver solver(asset);
        Accumulator clock;
        int tick = 0;
        for (const double dt : intervals) {
            const auto due = clock.consume(dt);
            for (std::uint32_t k = 0; k < due; ++k) {
                ++tick;
                const Motion pose(p, tick);
                EXPECT_EQ(pose.step(solver), Result::Simulated);
            }
        }
        return std::pair{tick,
                         std::vector<Vec>(solver.positions().begin(), solver.positions().end())};
    };

    const std::vector<double> rate_60(60, 1.0 / 60.0);
    const std::vector<double> rate_30(30, 1.0 / 30.0);
    const std::vector<double> rate_120(120, 1.0 / 120.0);
    std::vector<double> uneven;
    for (int i = 0; i < 10; ++i) {
        for (const double dt : {0.004, 0.029, 0.011, 0.036, 0.020})
            uneven.push_back(dt);
    }

    const auto [ticks_60, pos_60] = run_schedule(rate_60);
    const auto [ticks_30, pos_30] = run_schedule(rate_30);
    const auto [ticks_120, pos_120] = run_schedule(rate_120);
    const auto [ticks_uneven, pos_uneven] = run_schedule(uneven);

    ASSERT_EQ(ticks_60, 60);
    EXPECT_EQ(ticks_30, 60);
    EXPECT_EQ(ticks_120, 60);
    EXPECT_EQ(ticks_uneven, 60);
    EXPECT_TRUE(Identical(pos_60, pos_30));
    EXPECT_TRUE(Identical(pos_60, pos_120));
    EXPECT_TRUE(Identical(pos_60, pos_uneven));

    Accumulator guard;
    EXPECT_EQ(guard.consume(std::numeric_limits<double>::quiet_NaN()), 0u);
    EXPECT_EQ(guard.consume(-0.05), 0u);
    EXPECT_EQ(guard.consume(0.005), 0u);
    EXPECT_GT(guard.remainder(), 0.0);
    EXPECT_EQ(guard.consume(5.0), Accumulator::kMaxTicks);
    EXPECT_EQ(guard.remainder(), 0.0);
}
} // namespace
