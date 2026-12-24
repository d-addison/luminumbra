// Jolt tunneling / penetration test ( of the second-class adversarial pass).
//
// Jolt's discrete solver can let a fast body pass THROUGH thin geometry in a single
// step if the body moves more than its own thickness per step. The projectile path
// (PhysicsSystem::create_dynamic_sphere) already opts into JPH::EMotionQuality::
// LinearCast (continuous collision) precisely to prevent this -- this test PINS that
// guarantee: a fast sphere fired straight down at a thin static terrain floor must
// COLLIDE with it and come to rest ABOVE the floor, never tunnel below it.
//
// The static "thin geometry" here is a flat HeightFieldShape chunk floor at y=8 built
// through the real PhysicsSystem::add_chunk_collision path (the same collider the live
// world uses), so the test exercises the production collide-and-slide, not a bespoke
// fixture. If Jolt's step ever tunnels (e.g. LinearCast is dropped, or the step grows
// past the floor thickness), the sphere ends up at y<0 and the assertion pins the
// failure with the penetration depth -- the mitigation (sub-stepping / linear cast)
// is then a separate decision, not a silent change.
//
// Registered as its own gtest exe (jolt_tunneling_test); links luminumbra_common,
// which carries Jolt.
#include "gtest/gtest.h"

#include "luminumbra/core/Types.h"
#include "systems/PhysicsSystem.h"
#include "world/Chunk.h"
#include "world/PlayerAvatar.h"

#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <glm/glm.hpp>

#include <cmath>
#include <memory>
#include <vector>

namespace {

using Luminumbra::Chunk;
using Luminumbra::IVec3;
using Luminumbra::Systems::PhysicsSystem;

// Builds a chunk with a FLAT heightmap floor at world height `floor_y`. The
// HeightFieldShape resolution is CHUNK_SIZE_X+1 per side (the +1 padding the live
// add_chunk_collision expects); add_chunk_collision gates on the chunk-center sample
// lying inside the chunk's vertical band [cc.y*CHUNK_SIZE_Y, (cc.y+1)*CHUNK_SIZE_Y),
// so floor_y must sit in [0,16) for a chunk at cc.y=0.
std::shared_ptr<Chunk> MakeFlatFloorChunk(const IVec3& coords, float floor_y) {
    auto chunk = std::make_shared<Chunk>(coords);
    const int side = Luminumbra::CHUNK_SIZE_X + 1;
    chunk->heightmap_data.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side),
                                 floor_y);
    return chunk;
}

// The plane passes through (8, 8, 8) and rises along +X.
std::shared_ptr<Chunk> MakeRamp(float grade) {
    auto ramp = MakeFlatFloorChunk(IVec3(0), 8.0f);
    constexpr int side = Luminumbra::CHUNK_SIZE_X + 1;
    for (int z = 0; z < side; ++z) {
        for (int x = 0; x < side; ++x) {
            ramp->heightmap_data[static_cast<std::size_t>(z * side + x)] =
                8.0f + grade * static_cast<float>(x - 8);
        }
    }
    return ramp;
}

// Steps the Jolt world a fixed number of 1/60 s sub-frames so the sphere travels its
// full descent under continuous collision.
void StepWorld(PhysicsSystem& physics, int frames) {
    for (int i = 0; i < frames; ++i) {
        physics.update(1.0f / 60.0f);
    }
}

} // namespace

TEST(JoltTunneling, FastSphereDoesNotTunnelThroughThinFloor) {
    PhysicsSystem physics;
    physics.startup();
    ASSERT_TRUE(physics.is_started());

    // A flat collision floor at y = 8 inside the chunk at (0,0,0). Its heightfield
    // origin is the chunk corner (0,0,0) spanning world x,z in [0, CHUNK_SIZE_X].
    constexpr float kFloorY = 8.0f;
    auto floor = MakeFlatFloorChunk(IVec3(0, 0, 0), kFloorY);
    physics.add_chunk_collision(*floor);

    // Fire a small sphere straight DOWN at the floor at high speed from well above it,
    // centered over the heightfield (x=z=8). At 80 m/s and a 1/60 s step that is ~1.33
    // m/step -- far more than the sphere's 0.25 m diameter, so a DISCRETE solver would
    // tunnel. LinearCast must catch it.
    const glm::vec3 spawn(8.0f, 25.0f, 8.0f);
    const glm::vec3 velocity(0.0f, -80.0f, 0.0f);
    constexpr float kRadius = 0.25f;
    const JPH::BodyID ball = physics.create_dynamic_sphere(spawn, velocity, kRadius);
    ASSERT_FALSE(ball.IsInvalid());

    // 240 frames (4 s) is ample for a 17 m descent + settle.
    StepWorld(physics, 240);

    const glm::vec3 rest = physics.get_body_position(ball);
    const float penetration = (kFloorY - kRadius) - rest.y; // >0 means it sank into/below the floor

    // The sphere must rest ON the floor (its center at >= floor_y - radius, within a
    // tolerance for Jolt's penetration-recovery slop), and CRUCIALLY must not be below
    // the floor plane -- that would be a tunnel-through.
    EXPECT_GT(rest.y, 0.0f) << "the sphere tunneled to or below the world floor (y=" << rest.y
                            << ") -- it passed through the thin geometry";
    EXPECT_GE(rest.y, kFloorY - kRadius - 0.5f)
        << "the sphere penetrated the floor by " << penetration << " m (rest y=" << rest.y
        << ", floor y=" << kFloorY << ") -- discrete-step tunneling through thin geometry";

    physics.destroy_body(ball);
    physics.shutdown();
}

TEST(JoltTunneling, SlowSphereAlsoRestsOnTheFloor) {
    // Control: a SLOW sphere (no tunneling risk) must rest on the same floor. If this
    // fails, the floor collider itself is wrong and the fast-sphere result above would
    // be a false pass (the ball falls forever in empty space).
    PhysicsSystem physics;
    physics.startup();
    ASSERT_TRUE(physics.is_started());

    constexpr float kFloorY = 8.0f;
    auto floor = MakeFlatFloorChunk(IVec3(0, 0, 0), kFloorY);
    physics.add_chunk_collision(*floor);

    constexpr float kRadius = 0.25f;
    const JPH::BodyID ball = physics.create_dynamic_sphere(
        glm::vec3(8.0f, 12.0f, 8.0f), glm::vec3(0.0f, -2.0f, 0.0f), kRadius);
    ASSERT_FALSE(ball.IsInvalid());
    StepWorld(physics, 300);

    const glm::vec3 rest = physics.get_body_position(ball);
    EXPECT_GE(rest.y, kFloorY - kRadius - 0.5f)
        << "slow sphere did not rest on the floor (rest y=" << rest.y
        << ") -- the collider is not present";
    EXPECT_LE(rest.y, kFloorY + 5.0f)
        << "slow sphere came to rest implausibly high (rest y=" << rest.y << ")";

    physics.destroy_body(ball);
    physics.shutdown();
}

TEST(JoltRuntimeLifetime, OverlappingWorldsShareTheProcessFactory) {
    PhysicsSystem first;
    PhysicsSystem second;

    first.startup();
    second.startup();
    ASSERT_TRUE(first.is_started());
    ASSERT_TRUE(second.is_started());

    first.shutdown();
    EXPECT_TRUE(second.is_started());
    EXPECT_NO_THROW(second.update(1.0f / 60.0f));

    second.shutdown();
}

TEST(LocalPlayerCollision, StanceChangesPreserveFeetAndRefuseLowCeilings) {
    PhysicsSystem physics;
    physics.startup();
    ASSERT_TRUE(physics.is_started());
    constexpr float kFloorY = 14.0f;
    auto floor = MakeFlatFloorChunk(IVec3(0, 0, 0), kFloorY);
    physics.add_chunk_collision(*floor);
    physics.create_player_controller({8.0f, kFloorY + 0.24f, 8.0f});
    for (int frame = 0; frame < 120; ++frame) {
        physics.update_player(glm::vec3(0.0f), false, 0.0f, 0.05f);
        physics.update(0.05f);
    }
    ASSERT_TRUE(physics.is_player_grounded());
    const auto feet = physics.get_player_position();
    ASSERT_NEAR(feet.y, kFloorY, 0.05f);
    for (int transition = 0; transition < 5; ++transition) {
        ASSERT_TRUE(physics.set_player_crouched(true));
        EXPECT_EQ(physics.get_player_position(), feet);
        EXPECT_TRUE(physics.player_has_space_to_stand());
        ASSERT_TRUE(physics.set_player_crouched(false));
        EXPECT_EQ(physics.get_player_position(), feet);
    }

    ASSERT_TRUE(physics.set_player_crouched(true));
    // A 2.1 m clearance fits the existing 1.7 m crouched capsule but blocks the
    // 2.6 m standing capsule. A separate vertical chunk keeps both colliders live.
    auto ceiling = MakeFlatFloorChunk(IVec3(0, 1, 0), kFloorY + 2.1f);
    physics.add_chunk_collision(*ceiling);
    EXPECT_FALSE(physics.player_has_space_to_stand());
    EXPECT_FALSE(physics.set_player_crouched(false));
    EXPECT_EQ(physics.get_player_position(), feet);
    EXPECT_TRUE(physics.set_player_crouched(true));
    physics.remove_chunk_collision(ceiling->get_id());
    EXPECT_TRUE(physics.player_has_space_to_stand());
    EXPECT_TRUE(physics.set_player_crouched(false));
    EXPECT_EQ(physics.get_player_position(), feet);
    physics.shutdown();
}

TEST(LocalPlayerCollision, LowerSphereSupportsWalkingOnFortyFiveDegreeSlope) {
    PhysicsSystem physics;
    physics.startup();
    ASSERT_TRUE(physics.is_started());
    auto ramp = MakeRamp(1.0f);
    physics.add_chunk_collision(*ramp);
    physics.create_player_controller({8.0f, 8.24f, 8.0f});
    for (int frame = 0; frame < 60; ++frame) {
        physics.update_player(glm::vec3(0.0f), false, 0.0f, 1.0f / 60.0f);
        physics.update(1.0f / 60.0f);
    }
    ASSERT_TRUE(physics.is_player_grounded());
    const auto before = physics.get_player_position();
    for (int frame = 0; frame < 30; ++frame) {
        physics.update_player({3.0f, 0.0f, 0.0f}, false, 0.0f, 1.0f / 60.0f);
        physics.update(1.0f / 60.0f);
        EXPECT_TRUE(physics.is_player_grounded());
    }
    const auto after = physics.get_player_position();
    EXPECT_GT(after.x, before.x);
    EXPECT_GT(after.y, before.y);
    EXPECT_NEAR(after.y - after.x, 0.0f, 0.3f);
    physics.shutdown();
}

// The game puts a creature back to its saved state before each step. A creature whose body
// was just made again, as after a reload, must take exactly the same path.
TEST(CreatureAvatar, ReloadedCreatureFollowsTheGroundLikeAKeptOne) {
    for (const float grade : {0.0f, 0.3f, -0.3f, 0.7f}) {
        SCOPED_TRACE(grade);
        PhysicsSystem physics;
        physics.startup();
        auto ramp = MakeRamp(grade);
        ASSERT_TRUE(physics.add_chunk_collision(*ramp));
        glm::vec3 position{8.0f, 8.5f, 8.25f};
        glm::vec3 velocity{0.0f};
        bool grounded = false;
        const auto kept = physics.create_creature_avatar(position, velocity, grounded);
        int walked = 0;
        for (int tick = 0; tick < 90; ++tick) {
            SCOPED_TRACE(tick);
            const glm::vec2 wish{tick < 30 ? 0.0f : -2.0f, tick < 30 ? 0.0f : 0.5f};
            physics.reset_creature_avatar(kept, position, velocity, grounded);
            const auto loaded = physics.create_creature_avatar(position, velocity, grounded);
            physics.step_creature_avatar(kept, wish, 1.0f / 30.0f);
            physics.step_creature_avatar(loaded, wish, 1.0f / 30.0f);
            ASSERT_EQ(physics.get_avatar_position(kept), physics.get_avatar_position(loaded));
            ASSERT_EQ(physics.get_avatar_velocity(kept), physics.get_avatar_velocity(loaded));
            ASSERT_EQ(physics.is_avatar_grounded(kept), physics.is_avatar_grounded(loaded));
            physics.remove_avatar_character(loaded);
            position = physics.get_avatar_position(kept);
            velocity = physics.get_avatar_velocity(kept);
            grounded = physics.is_avatar_grounded(kept);
            walked += tick >= 30 && grounded;
        }
        EXPECT_GT(walked, 50);
        physics.shutdown();
    }
}

namespace {
class WalkingCapsule : public testing::TestWithParam<int> {
protected:
    void SetUp() override {
        physics.startup();
        ASSERT_TRUE(physics.is_started());
        dt = 1.0f / static_cast<float>(GetParam());
    }

    void Settle(float grade) {
        ramp = MakeRamp(grade);
        ASSERT_TRUE(physics.add_chunk_collision(*ramp));
        const glm::vec3 start{8.0f, 8.5f, 8.25f};
        ASSERT_TRUE(physics.create_player_controller(start));
        avatar = physics.create_avatar_character(start);
        ASSERT_NE(avatar, PhysicsSystem::kInvalidAvatar);
        for (int frame = 0; frame < GetParam(); ++frame) {
            Walk(0.0f);
        }
        ASSERT_TRUE(physics.is_player_grounded());
        ASSERT_TRUE(physics.is_avatar_grounded(avatar));
        ASSERT_EQ(physics.get_player_position(), physics.get_avatar_position(avatar));
        const auto feet = physics.get_player_position();
        ASSERT_NEAR(feet.y, 8.0f + grade * (feet.x - 8.0f), 0.3f);
    }

    void Walk(float speed) {
        physics.update_player({speed, 0, 0}, false, 0, dt);
        physics.set_avatar_wish_velocity(avatar, {speed, 0});
        physics.update_avatars(dt);
    }

    PhysicsSystem physics;
    std::shared_ptr<Chunk> ramp;
    std::size_t avatar = PhysicsSystem::kInvalidAvatar;
    float dt = 0;
};

TEST_P(WalkingCapsule, IdleHoldsUntilSupportIsRemoved) {
    ASSERT_NO_FATAL_FAILURE(Settle(0.75f));
    const auto anchor = physics.get_player_position();
    for (int frame = 0; frame < 4 * GetParam(); ++frame) {
        Walk(0.0f);
        ASSERT_TRUE(physics.is_player_grounded()) << frame;
        ASSERT_TRUE(physics.is_avatar_grounded(avatar)) << frame;
        const auto feet = physics.get_player_position();
        ASSERT_LE(glm::distance(feet, anchor), 0.001f) << frame;
        ASSERT_EQ(physics.get_avatar_position(avatar), feet);
    }
    physics.remove_chunk_collision(ramp->get_id());
    for (int frame = 0; frame < GetParam() / 2; ++frame) {
        Walk(0.0f);
    }
    EXPECT_FALSE(physics.is_player_grounded());
    EXPECT_FALSE(physics.is_avatar_grounded(avatar));
    EXPECT_LT(physics.get_player_position().y, anchor.y - 0.5f);
}

TEST_P(WalkingCapsule, SlowUphillTravelFollowsTheWalkableTangent) {
    for (const float grade : {0.5f, 0.75f, 1.0f}) {
        SCOPED_TRACE(grade);
        ASSERT_NO_FATAL_FAILURE(Settle(grade));
        const auto start = physics.get_player_position();
        for (int frame = 0; frame < 2 * GetParam(); ++frame) {
            Walk(1.0f);
            ASSERT_TRUE(physics.is_player_grounded()) << frame;
            ASSERT_TRUE(physics.is_avatar_grounded(avatar)) << frame;
            ASSERT_EQ(physics.get_avatar_position(avatar), physics.get_player_position());
        }
        // Project two metres of horizontal wish onto the plane's (1, grade, 0) tangent.
        const auto travel = physics.get_player_position() - start;
        const float run = 2.0f / (1.0f + grade * grade);
        EXPECT_NEAR(travel.x, run, 0.08f);
        EXPECT_NEAR(travel.y, run * grade, 0.08f);
        EXPECT_NEAR(travel.z, 0.0f, 0.01f);

        const auto crest = physics.get_player_position();
        for (int frame = 0; frame < GetParam(); ++frame) {
            Walk(-1.0f);
            ASSERT_TRUE(physics.is_player_grounded()) << frame;
        }
        const auto descent = physics.get_player_position() - crest;
        EXPECT_NEAR(descent.x, -1.0f, 0.05f);
        EXPECT_NEAR(descent.y, -grade, 0.05f);
        EXPECT_EQ(physics.get_avatar_position(avatar), physics.get_player_position());
        physics.remove_avatar_character(avatar);
        physics.remove_chunk_collision(ramp->get_id());
    }
}

TEST_P(WalkingCapsule, JumpLeavesWalkableRampAndLands) {
    ASSERT_NO_FATAL_FAILURE(Settle(0.75f));
    const auto launch = physics.get_player_position();
    physics.update_player({}, true, 5.0f, dt);
    ASSERT_FALSE(physics.is_player_grounded());
    EXPECT_NEAR(physics.get_player_position().y - launch.y, 5.0f * dt, 0.001f);
    for (int frame = 1; frame < GetParam() / 2; ++frame) {
        physics.update_player({}, false, 0, dt);
        ASSERT_FALSE(physics.is_player_grounded());
    }
    EXPECT_GT(physics.get_player_position().y, launch.y + 1.0f);
    for (int frame = 0; frame < GetParam(); ++frame) {
        physics.update_player({}, false, 0, dt);
    }
    ASSERT_TRUE(physics.is_player_grounded());
    const auto landed = physics.get_player_position();
    EXPECT_NEAR(landed.y - launch.y, 0.75f * (landed.x - launch.x), 0.03f);
}

TEST_P(WalkingCapsule, SteepTerrainSlidesWithoutPenetrating) {
    constexpr float grade = 1.5f;
    ramp = MakeRamp(grade);
    ASSERT_TRUE(physics.add_chunk_collision(*ramp));
    ASSERT_TRUE(physics.create_player_controller({8, 8.5f, 8.25f}));
    for (int frame = 0; frame < GetParam(); ++frame) {
        physics.update_player({}, false, 0, dt);
        ASSERT_FALSE(physics.is_player_grounded());
        const auto feet = physics.get_player_position();
        // Signed distance from the lower sphere centre to the plane, including padding.
        const auto gap = feet.y + 0.4f - (8.0f + grade * (feet.x - 8.0f));
        ASSERT_NEAR(gap / std::sqrt(1.0f + grade * grade), 0.42f, 0.1f);
    }
    EXPECT_LT(physics.get_player_position().x, 7.5f);
    EXPECT_LT(physics.get_player_position().y, 7.75f);
}

TEST_P(WalkingCapsule, ClimbsVerticalRiser) {
    ASSERT_NO_FATAL_FAILURE(Settle(0.0f));
    // A vertical face taller than the lower sphere radius requires the stair sweep.
    const JPH::RefConst<JPH::Shape> box = new JPH::BoxShape(JPH::Vec3(2, 0.25f, 2));
    const auto step = JPH::RotatedTranslatedShapeSettings(
                          JPH::Vec3(11, 8.25f, 8), JPH::Quat::sIdentity(), box.GetPtr())
                          .Create();
    ASSERT_FALSE(step.HasError());
    Chunk platform(IVec3(0, 1, 0));
    ASSERT_TRUE(physics.publish_chunk_collision(platform, step.Get(), false));
    for (int frame = 0; frame < GetParam(); ++frame) {
        Walk(3.0f);
    }
    ASSERT_TRUE(physics.is_player_grounded());
    const auto feet = physics.get_player_position();
    EXPECT_GT(feet.x, 10.0f);
    EXPECT_NEAR(feet.y, 8.5f, 0.05f);
    EXPECT_EQ(physics.get_avatar_position(avatar), feet);
}

TEST_P(WalkingCapsule, FlatIdleSnapshotHasNoVerticalMotion) {
    ASSERT_NO_FATAL_FAILURE(Settle(0.0f));
    Luminumbra::World::PlayerAvatar owner;
    owner.position = physics.get_avatar_position(avatar);
    owner.velocity = physics.get_avatar_velocity(avatar);
    const auto snapshot = Luminumbra::World::BuildAvatarEntitySnapshot({owner});
    ASSERT_EQ(snapshot.entities.size(), 1u);
    const auto& components = snapshot.entities.front().components;
    ASSERT_EQ(components.size(), 1u);
    const auto& data = components.front().data;
    EXPECT_EQ(data.at("px_mm"), 8000);
    EXPECT_EQ(data.at("pz_mm"), 8250);
    EXPECT_EQ(data.at("vy_mm_s"), 0);
}

INSTANTIATE_TEST_SUITE_P(FrameRates, WalkingCapsule, testing::Values(20, 30, 60, 120, 144));
} // namespace
