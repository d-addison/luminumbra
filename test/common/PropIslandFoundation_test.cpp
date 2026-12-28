#include "props/PropCodec.h"
#include "systems/PhysicsSystem.h"
#include "systems/PropIsland.h"
#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>

namespace {
using namespace Luminumbra::Systems;
using Luminumbra::Props::Digest;

std::optional<PropMaterial> Material(std::string_view id) {
    if (id == "block")
        return PropMaterial{1000, 600, 0};
    if (id == "heavy")
        return PropMaterial{4000, 0, 0};
    if (id == "smooth")
        return PropMaterial{1000, 0, 0};
    return {};
}

PropBody Box(std::uint64_t id, float x, float y) {
    PropBody b;
    b.id = b.group = b.part = id;
    b.mass_g = b.part_mass_g = 1000;
    b.position = {x, y, 0};
    PropSolid solid;
    solid.material_id = "block";
    solid.half_extent = {0.05f, 0.05f, 0.05f};
    b.solids.push_back(solid);
    return b;
}

PropScene Stack() {
    PropScene s;
    s.floor_material_id = "block";
    s.bodies = {Box(1, 0, 0.05f), Box(2, 0, 0.151f), Box(3, 2, 1), Box(4, 2.2f, 1), Box(5, 5, 2)};
    s.bodies[1].group = 1;
    auto& compound = s.bodies[2];
    compound.solids.front().offset = {-0.05f, 0, 0};
    compound.solids.push_back(compound.solids.front());
    compound.solids.back().offset[0] = 0.05f;
    compound.mass_g = compound.part_mass_g = 2000;
    s.bodies[3].group = 3;
    s.links.push_back({3, 4, {2.125f, 1, 0}});
    s.bodies[4].velocity = {0, -100, 0};
    return s;
}

// A missing body fails the calling test instead of reading an empty optional.
PropMotion MotionOf(const PropIsland& island, std::uint64_t body) {
    const auto motion = island.Motion(body);
    if (!motion.has_value())
        throw std::out_of_range("no body " + std::to_string(body));
    return *motion;
}

TEST(PropIslandContinuation, OrderedContactsWarmStartAndConstrainedThrow) {
    const auto scene = Stack();
    PropIsland one, many, restored;
    ASSERT_TRUE(one.Open(scene, Material));
    auto reversed = scene;
    std::ranges::reverse(reversed.bodies);
    ASSERT_TRUE(many.Open(reversed, Material, 3));
    std::string trace;
    std::size_t witnesses = 0;
    for (std::uint64_t t = 1; t <= 65; ++t) {
        std::vector<PropInput> inputs;
        if (t == 3)
            inputs = {{3, 7, 1, PropWake::Impulse, {0, 0, 0.4f}, {}},
                      {2, 4, 1, PropWake::Impulse, {1.8f, 0, 0}, {0, 0.04f, 0}}};
        PropStep a, b, c;
        ASSERT_TRUE(one.Step(t, inputs, {}, a)) << t;
        std::ranges::reverse(inputs);
        ASSERT_TRUE(many.Step(t, inputs, {}, b));
        const auto snapshot = one.Capture();
        ASSERT_FALSE(snapshot.empty()) << t;
        ASSERT_EQ(snapshot, many.Capture()) << t;
        ASSERT_EQ(a.contacts, b.contacts);
        EXPECT_TRUE(std::ranges::is_sorted(a.contacts));
        witnesses += a.contacts.size();
        trace += Digest(snapshot);
        if (t == 4) {
            ASSERT_FALSE(a.contacts.empty());
            EXPECT_GT(std::abs(MotionOf(one, 3).velocity[1]), 0.1f);
            ASSERT_TRUE(restored.Restore(reversed, Material, snapshot, 2));
        } else if (t > 4) {
            ASSERT_TRUE(restored.Step(t, inputs, {}, c)) << t;
            ASSERT_EQ(a.contacts, c.contacts) << t;
            ASSERT_EQ(snapshot, restored.Capture()) << t;
        }
        ASSERT_GT(MotionOf(one, 5).position[1], -0.05f);
    }
    EXPECT_GT(witnesses, 30u);
    EXPECT_GT(MotionOf(one, 2).position[0], 0.1f);
    EXPECT_NEAR(MotionOf(one, 2).position[1], 0.05f, 0.01f);
    RecordProperty("trace_sha256", Digest(trace));
    RecordProperty("contacts", static_cast<int>(witnesses));
}

TEST(PropIslandContinuation, SupportedSleepThenOneWakeAndNoDrift) {
    auto scene = Stack();
    scene.bodies.resize(2);
    scene.links.clear();
    PropIsland island, resume;
    ASSERT_TRUE(island.Open(scene, Material));
    PropStep result;
    std::uint64_t t = 0;
    for (; t < 90;) {
        ASSERT_TRUE(island.Step(++t, {}, {}, result));
        if (!result.settled.empty())
            break;
        if (t == 18) {
            ASSERT_TRUE(resume.Restore(scene, Material, island.Capture()));
        }
        if (t > 18) {
            PropStep other;
            ASSERT_TRUE(resume.Step(t, {}, {}, other));
            EXPECT_EQ(result.settled, other.settled);
            EXPECT_EQ(Digest(island.Capture()), Digest(resume.Capture()));
        }
    }
    ASSERT_EQ(result.settled.size(), 1u);
    EXPECT_GE(t, 30u);
    const auto pose = MotionOf(island, 2);
    ASSERT_FALSE(pose.active);
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(island.Step(++t, {}, {}, result));
        EXPECT_TRUE(result.settled.empty());
        EXPECT_TRUE(result.contacts.empty());
        EXPECT_EQ(MotionOf(island, 2).position, pose.position);
        EXPECT_EQ(MotionOf(island, 2).rotation, pose.rotation);
    }
    const PropInput support{1, 0, 1, PropWake::Support};
    ASSERT_TRUE(island.Step(++t, {&support, 1}, {}, result));
    EXPECT_EQ(result.woke, std::vector<std::uint64_t>{1});
    EXPECT_TRUE(MotionOf(island, 2).active);
}

// One box falls onto an obstacle half a metre high.
class PropObstacleTest : public testing::Test {
protected:
    PropScene scene;
    PropIsland island;
    PropStep result;
    std::uint64_t tick = 0;

    void SetUp() override {
        scene.floor_material_id = "block";
        scene.bodies = {Box(1, 0, 0.6f)};
        scene.obstacles.push_back({{0, 0.25f, 0}, {0.5f, 0.25f, 0.5f}, {0, 0, 0, 1}, "block"});
        ASSERT_TRUE(island.Open(scene, Material));
        StepTo(5);
    }
    void StepTo(std::uint64_t last) {
        while (tick < last)
            ASSERT_TRUE(island.Step(++tick, {}, {}, result));
    }
};

TEST_F(PropObstacleTest, CarriesAPropAndIsNamedInItsContacts) {
    const auto on_obstacle = [](const PropContact& contact) {
        return contact.first == 0 && contact.first_solid == 1;
    };
    bool touched = false;
    while (tick < 60) {
        StepTo(tick + 1);
        touched = touched || std::ranges::any_of(result.contacts, on_obstacle);
    }
    EXPECT_TRUE(touched);
    EXPECT_NEAR(MotionOf(island, 1).position[1], 0.55f, 0.02f) << "on the obstacle, not the floor";
}

TEST_F(PropObstacleTest, ARestoredIslandGoesOnTheSame) {
    PropIsland resume;
    ASSERT_TRUE(resume.Restore(scene, Material, island.Capture()));
    PropStep other;
    for (std::uint64_t t = tick; t < 60;)
        ASSERT_TRUE(resume.Step(++t, {}, {}, other));
    StepTo(60);
    EXPECT_EQ(island.Capture(), resume.Capture());
}

TEST_F(PropObstacleTest, ASnapshotNeedsTheSameObstacles) {
    // With a single obstacle its contacts carry the same number as those of a floor alone.
    scene.obstacles.push_back({{5, 0.25f, 0}, {0.5f, 0.25f, 0.5f}, {0, 0, 0, 1}, "block"});
    tick = 0;
    ASSERT_TRUE(island.Open(scene, Material));
    StepTo(5);
    const auto snapshot = island.Capture();
    StepTo(20); // still awake: a sleeping box keeps no contacts
    ASSERT_TRUE(MotionOf(island, 1).active);
    const auto touching = island.Capture();
    EXPECT_TRUE(PropIsland::Inspect(touching, 2));
    EXPECT_FALSE(PropIsland::Inspect(touching)) << "the scene has obstacles";

    scene.obstacles[0].center[0] = 0.1f;
    PropIsland resume;
    EXPECT_FALSE(resume.Restore(scene, Material, snapshot));
}

TEST(PropIslandContinuation, CompleteHorizonAndRefusalDoNotSpendTick) {
    auto scene = Stack();
    PropIsland island, copy;
    ASSERT_TRUE(island.Open(scene, Material));
    const auto start = island.Capture();
    ASSERT_FALSE(start.empty());
    PropHorizon h;
    h.characters = 65;
    PropStep result;
    EXPECT_FALSE(island.Step(1, {}, h, result));
    h.characters = 64;
    h.contacts = 4096;
    EXPECT_FALSE(island.Step(1, {}, h, result));
    EXPECT_EQ(start, island.Capture());
    h.contacts = 0;
    h.available = [](auto) {
        return false;
    };
    const PropInput event{3, 0, 1, PropWake::Drive};
    ASSERT_TRUE(island.Step(1, {&event, 1}, h, result));
    EXPECT_EQ(result.suspended, 5u);
    EXPECT_EQ(MotionOf(island, 3).pending, PropWake::Drive);
    EXPECT_TRUE(MotionOf(island, 4).suspended);
    EXPECT_FLOAT_EQ(MotionOf(island, 5).velocity[1], -100);
    EXPECT_FLOAT_EQ(MotionOf(island, 5).position[1], 2);
    ASSERT_TRUE(copy.Restore(scene, Material, island.Capture()));
    EXPECT_FALSE(island.Step(1, {}, {}, result));
    ASSERT_TRUE(island.Step(2, {}, {}, result));
    ASSERT_TRUE(copy.Step(2, {}, {}, result));
    EXPECT_EQ(copy.Capture(), island.Capture());
    EXPECT_LT(MotionOf(island, 5).position[1], 1);
    EXPECT_FALSE(MotionOf(island, 4).suspended);
}

TEST(PropIslandContinuation, ChangedRecipeAndDamagedCacheRefuseAtomically) {
    const auto scene = Stack();
    PropIsland island;
    ASSERT_TRUE(island.Open(scene, Material));
    PropStep step;
    ASSERT_TRUE(island.Step(1, {}, {}, step));
    auto bytes = island.Capture();
    ASSERT_FALSE(bytes.empty());
    auto wrong = scene;
    auto& solid = wrong.bodies[2].solids[0];
    solid.kind = PropSolid::Kind::Sphere;
    solid.half_extent = {0.062035f, 0, 0};
    ASSERT_FALSE(island.Restore(wrong, Material, bytes));
    EXPECT_FALSE(island.Restore(scene, Material, bytes.substr(0, bytes.size() - 1)));
    auto bad = bytes.substr(0, bytes.size() - 64);
    bad.erase(bad.size() - 16, 4);
    bad += Digest(bad);
    EXPECT_FALSE(island.Restore(scene, Material, bad));
    wrong = scene;
    wrong.bodies[0].solids.front().material_id = "Bad";
    EXPECT_FALSE(island.Open(wrong, Material));
    wrong = scene;
    wrong.bodies[0].part_mass_g += 1;
    EXPECT_FALSE(island.Open(wrong, Material));
    EXPECT_EQ(island.Capture(), bytes);
}

TEST(PropIslandContinuation, LegacyBoundIsIndependentOfRegisteredBlockers) {
    static_assert(PhysicsSystem::kMaxRestoredBodies == 128);
    for (const std::size_t n : {129u, 1024u}) {
        PropScene scene;
        scene.floor_material_id = "block";
        for (std::size_t i = 0; i < n; ++i) {
            auto b = Box(i + 1, static_cast<float>(i % 32), 0.05f);
            b.position[2] = static_cast<float>(i / 32);
            b.asleep = true;
            b.part = b.group = i / 2 + 1;
            b.part_mass_g = (n % 2 && i == n - 1) ? 1000 : 2000;
            scene.bodies.push_back(b);
        }
        PropIsland island, copy;
        ASSERT_TRUE(island.Open(scene, Material));
        const auto bytes = island.Capture();
        ASSERT_FALSE(bytes.empty());
        EXPECT_LE(bytes.size(), PropIsland::kMaxBytes);
        ASSERT_TRUE(copy.Restore(scene, Material, bytes, 2));
        EXPECT_EQ(bytes, copy.Capture());
        EXPECT_TRUE(copy.Motion(n));
        PropStep result;
        ASSERT_TRUE(copy.Step(1, {}, {}, result));
        EXPECT_EQ(result.awake, 0u);
        RecordProperty("bytes_" + std::to_string(n), static_cast<int>(bytes.size()));
        for (auto& b : scene.bodies)
            b.asleep = false;
        EXPECT_FALSE(island.Open(scene, Material));
    }
}

TEST(PropIslandContinuation, EqualImpulseShowsMassOnFirstTick) {
    PropScene scene;
    scene.floor_material_id = "smooth";
    scene.bodies = {Box(1, 0, 3), Box(2, 8, 3)};
    scene.bodies[0].solids[0].material_id = "smooth";
    scene.bodies[1].solids[0].material_id = "heavy";
    scene.bodies[1].mass_g = scene.bodies[1].part_mass_g = 4000;
    PropIsland island;
    ASSERT_TRUE(island.Open(scene, Material));
    const PropInput inputs[] = {{1, 1, 1, PropWake::Impulse, {1, 0, 0}, {}},
                                {2, 1, 2, PropWake::Impulse, {1, 0, 0}, {}}};
    PropStep result;
    ASSERT_TRUE(island.Step(1, inputs, {}, result));
    EXPECT_GT(MotionOf(island, 1).position[0], 0);
    EXPECT_NEAR(MotionOf(island, 1).velocity[0] / MotionOf(island, 2).velocity[0], 4, 0.08);
}

TEST(PropIslandContinuation, SharedTerrainColumnWidthAndRotatingReach) {
    PropScene scene;
    scene.floor_material_id = "block";
    auto b = Box(1, 27.8f, 2);
    b.solids[0].half_extent = {0.1f, 0.1f, 0.6f};
    b.mass_g = b.part_mass_g = 48000;
    b.spin = {0, 1, 0};
    scene.bodies.push_back(b);
    PropIsland island;
    ASSERT_TRUE(island.Open(scene, Material));
    PropHorizon h;
    // The circumscribed extremity plus the maximum throw touches x=32.
    // The project's 16 m terrain columns need the outer x=3 neighbour too.
    h.available = [](auto c) {
        return c[0] != 3;
    };
    PropStep result;
    ASSERT_TRUE(island.Step(1, {}, h, result));
    EXPECT_EQ(result.suspended, 1u);
    EXPECT_EQ(MotionOf(island, 1).spin, b.spin);
    EXPECT_EQ(MotionOf(island, 1).position, b.position);
    ASSERT_TRUE(island.Step(2, {}, {}, result));
    EXPECT_NE(MotionOf(island, 1).rotation, b.rotation);
}

TEST(PropIslandContinuation, PossibleContactReservesTheWholeSleepingGroup) {
    PropScene scene;
    scene.floor_material_id = "block";
    scene.bodies = {Box(1, 0, 0.05f), Box(2, 0.11f, 0.05f), Box(3, 70, 0.05f)};
    scene.bodies[0].velocity = {2, 0, 0};
    scene.bodies[1].asleep = scene.bodies[2].asleep = true;
    scene.bodies[2].group = 2;
    PropIsland island;
    ASSERT_TRUE(island.Open(scene, Material));
    PropHorizon h;
    h.available = [](auto c) {
        return c[0] != 4;
    };
    PropStep result;
    ASSERT_TRUE(island.Step(1, {}, h, result));
    EXPECT_EQ(result.paused, std::vector<std::uint64_t>{2});
    EXPECT_EQ(result.suspended, 2u);
    EXPECT_TRUE(MotionOf(island, 2).suspended);
    EXPECT_TRUE(MotionOf(island, 3).suspended);
    EXPECT_EQ(MotionOf(island, 2).position, scene.bodies[1].position);
    EXPECT_FALSE(result.contacts.empty());
    ASSERT_TRUE(island.Step(2, {}, {}, result));
    EXPECT_EQ(result.resumed, std::vector<std::uint64_t>{2});
}
} // namespace
