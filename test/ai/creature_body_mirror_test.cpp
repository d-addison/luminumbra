#include <gtest/gtest.h>

#include "ai/CreatureBodyMirror.h"
#include "ai/CreatureBrain.h"
#include "ai/CreaturePersistence.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"

#include <entt/entt.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace A = luminumbra::ai;
namespace B = luminumbra::body;
namespace C = Luminumbra::Components;
using Tier = A::CreatureBodyTier;

entt::entity Animal(entt::registry& r, std::uint64_t id, bool participating = true) {
    const auto e = r.create();
    r.emplace<C::TransformComponent>(e).position = {1.5f, 20.25f, -7.75f};
    r.emplace<C::CreatureComponent>(e).species_id = 1;
    auto& owner = r.emplace<C::CreatureRegionComponent>(e);
    owner.persistent_id = id;
    owner.owner_z = -1;
    owner.region_stamp = 12;
    r.emplace<C::CreatureCoarseComponent>(e);
    r.emplace<C::CreatureControllerComponent>(e, participating);
    r.emplace<C::CreatureLocomotionStateComponent>(e, .5f, 0.f, -2.f, true);
    return e;
}

TEST(CreatureBodyMirror, GrowingCapsuleStaysOnItsFeetInBothTiers) {
    entt::registry registry;
    const auto animal = Animal(registry, 1);
    A::GrowthPose pose;
    pose.eye_mm = 800;
    pose.radius_mm = 220;
    pose.height_mm = 1000;
    A::MirrorCreatureBody(registry, animal, true, pose);
    const auto& body = registry.get<A::CreatureBodyComponent>(animal);
    const auto& shape = body.shapes.shapes.front();
    EXPECT_EQ(shape.a.y, 220);
    EXPECT_EQ(shape.b.y, 780);
    EXPECT_EQ(shape.radius, 220);
    const auto first = body.profile_digest;
    auto& coarse = registry.get<C::CreatureCoarseComponent>(animal);
    coarse.tier = C::CreatureTier::Coarse;
    coarse.z_mm = -7750;
    pose.height_mm = 1600;
    pose.radius_mm = 300;
    A::MirrorCreatureBody(registry, animal, true, pose);
    EXPECT_EQ(shape.a.y, 300);
    EXPECT_EQ(shape.b.y, 1300);
    EXPECT_EQ(shape.radius, 300);
    EXPECT_NE(body.profile_digest, first);
    EXPECT_EQ(body.tier, Tier::Coarse);
}

TEST(CreatureBodyMirror, FollowsTheAvatarAndTheCoarseStep) {
    entt::registry r;
    const auto e = Animal(r, 5);
    // The avatar is what moves the animal, so it is no conflict.
    r.emplace<C::CreaturePhysicsComponent>(e);
    A::MirrorCreatureBody(r, e, true);
    const auto& body = r.get<A::CreatureBodyComponent>(e);
    EXPECT_EQ(body.tier, Tier::Full);
    EXPECT_EQ(body.state.key, (B::BodyKey{B::BodyKind::Creature, 5, 0}));
    EXPECT_EQ(body.state.tick, 12u);
    EXPECT_EQ(body.state.position_mm, (std::array<std::int64_t, 3>{1500, 20250, -7750}));
    EXPECT_EQ(body.state.velocity_mm_s, (std::array<std::int32_t, 3>{500, 0, -2000}));
    EXPECT_EQ(A::CreatureBodyConflict(r, e), nullptr);

    r.get<C::TransformComponent>(e).position.y = 21;
    r.get<C::CreatureLocomotionStateComponent>(e) = {0, 3, 0, false};
    r.get<C::CreatureRegionComponent>(e).region_stamp = 13;
    EXPECT_NE(A::CreatureBodyConflict(r, e), nullptr);
    A::MirrorCreatureBody(r, e, true);
    EXPECT_EQ(A::CreatureBodyConflict(r, e), nullptr);
    EXPECT_EQ(body.state.support, B::SupportFrame{});
    EXPECT_EQ(body.state.tick, 13u);

    auto& coarse = r.get<C::CreatureCoarseComponent>(e);
    coarse.tier = C::CreatureTier::Coarse;
    coarse.x_mm = 1500;
    coarse.y_mm = 21000;
    coarse.z_mm = -7750;
    A::MirrorCreatureBody(r, e, true);
    EXPECT_EQ(body.tier, Tier::Coarse);
    EXPECT_EQ(A::CreatureBodyConflict(r, e), nullptr);
    A::MirrorCreatureBody(r, e, false);
    EXPECT_EQ(body.tier, Tier::Suspended);
    EXPECT_EQ(A::CreatureBodyConflict(r, e), nullptr);
}

TEST(CreatureBodyMirror, OnlyAnimalsWithAControllerHaveABody) {
    entt::registry r;
    const auto e = Animal(r, 5, false);
    A::MirrorCreatureBody(r, e, true);
    EXPECT_FALSE(r.all_of<A::CreatureBodyComponent>(e));
    r.get<C::CreatureControllerComponent>(e).physics_controlled = true;
    A::MirrorCreatureBody(r, e, true);
    EXPECT_TRUE(r.all_of<A::CreatureBodyComponent>(e));
    r.get<C::CreatureControllerComponent>(e).physics_controlled = false;
    A::MirrorCreatureBody(r, e, true);
    EXPECT_FALSE(r.all_of<A::CreatureBodyComponent>(e));
}

TEST(CreatureBodyMirror, ARosterFromAnOlderSaveGetsBodies) {
    entt::registry old;
    Animal(old, 5);
    const auto text = A::SerializeCreatureSnapshot(A::BuildCreatureSnapshot(old));
    ASSERT_NE(text.find(A::kCreatureSchema), std::string::npos);
    A::CreatureSnapshot loaded;
    std::string error;
    ASSERT_TRUE(A::LoadCreatureSnapshot(text, loaded, error, {.bodies = true})) << error;
    entt::registry r;
    A::ApplyCreatureSnapshot(r, loaded);
    for (const auto e : r.view<C::CreatureComponent>())
        A::MirrorCreatureBody(r, e, true);
    const auto next = A::SerializeCreatureSnapshot(A::BuildCreatureSnapshot(r, {.bodies = true}));
    EXPECT_NE(next.find(A::kCreatureBodySchema), std::string::npos);
    ASSERT_TRUE(A::LoadCreatureSnapshot(next, loaded, error, {.bodies = true})) << error;
    entt::registry again;
    A::ApplyCreatureSnapshot(again, loaded);
    for (const auto e : again.view<C::CreatureComponent>())
        A::MirrorCreatureBody(again, e, true);
    EXPECT_EQ(A::SerializeCreatureSnapshot(A::BuildCreatureSnapshot(again, {.bodies = true})),
              next);
}

TEST(CreatureOwnerPlan, HandsOutOwnersInAStableOrder) {
    entt::registry r;
    std::vector<A::CreatureOwnerCandidate> all;
    for (std::uint64_t id = 1; id <= 6; ++id)
        all.push_back({Animal(r, id), 20});
    const auto kinematic = Animal(r, 7, false);
    all.push_back({kinematic, 90});
    r.get<C::CreatureLocomotionStateComponent>(all[5].entity).grounded = false; // in the air
    r.get<C::CreatureComponent>(all[4].entity).last_action =
        static_cast<int>(A::CreatureAction::Flee);
    all[3].distance_m = 2;
    for (const auto& candidate : all)
        A::MirrorCreatureBody(r, candidate.entity, true);
    const auto chosen = [&](std::size_t free) {
        auto result = A::PlanCreatureOwners(r, all, free);
        std::sort(result.begin(), result.end());
        return result;
    };
    const auto expect = [&](std::vector<entt::entity> wanted) {
        wanted.push_back(kinematic); // needs no owner
        std::sort(wanted.begin(), wanted.end());
        return wanted;
    };
    for (int pass = 0; pass < 2; ++pass) {
        const auto at = [&](std::uint64_t id) {
            return entt::entity{static_cast<std::uint32_t>(id - 1)};
        };
        EXPECT_EQ(chosen(0), expect({}));
        EXPECT_EQ(chosen(1), expect({at(6)}));
        EXPECT_EQ(chosen(2), expect({at(6), at(5)}));
        EXPECT_EQ(chosen(3), expect({at(6), at(5), at(4)}));
        EXPECT_EQ(chosen(4), expect({at(6), at(5), at(4), at(1)}));
        EXPECT_EQ(chosen(6).size(), 7u);
        std::reverse(all.begin(), all.end());
    }
}
} // namespace
