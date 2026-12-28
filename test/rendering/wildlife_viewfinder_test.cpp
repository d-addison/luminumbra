// Which animal `--timelapse-creatures` photographs, and from where.

#include "game/WildlifePresentation.h"
#include "game/WildlifeViewfinder.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <memory>
#include <vector>

namespace {
namespace C = Luminumbra::Components;
using namespace Luminumbra::Client;
using Luminumbra::Vec3;

WildlifeSubject Animal(std::uint32_t id, Vec3 feet, std::uint16_t species = 1) {
    return {.entity = entt::entity{id}, .species = species, .feet = feet, .height = 1.0f};
}

WildlifeSurroundings Flat() {
    return {.ground = [](float, float) {
        return 0.0f;
    }};
}

// A shot of no animal when there is none.
WildlifeShot Choose(const std::vector<WildlifeSubject>& animals,
                    const WildlifeSurroundings& around,
                    const WildlifeShot* previous = nullptr) {
    return ChooseWildlifeShot(animals, animals, Vec3(0.0f), around, previous)
        .value_or(WildlifeShot{});
}

bool Found(const WildlifeShot& shot) {
    return shot.entity != entt::entity{entt::null};
}

TEST(WildlifeViewfinder, FramesTheNearestAnimalFromJustAboveItsEyes) {
    const auto shot = Choose({Animal(1, {90, 0, 0}), Animal(2, {0, 0, 40})}, Flat());
    ASSERT_TRUE(Found(shot));
    EXPECT_EQ(shot.entity, entt::entity{2});
    EXPECT_GE(shot.distance, kNearestWildlifeShotM - 0.01f);
    EXPECT_LE(shot.distance, kFarthestWildlifeShotM + 0.01f);
    EXPECT_NEAR(shot.distance, glm::distance(shot.camera, shot.target), 1e-4f);
    EXPECT_GT(shot.camera.y, 0.8f); // its eyes
    EXPECT_LT(shot.camera.y, 1.8f);
    EXPECT_EQ(shot.in_view, 1u);
}

TEST(WildlifeViewfinder, NoAnimalMeansNoPicture) {
    EXPECT_FALSE(Found(Choose({}, Flat())));
}

TEST(WildlifeViewfinder, ShowsTheHerdBehindTheNearestAnimal) {
    const std::vector herd{Animal(1, {0, 0, 20}), Animal(2, {2, 0, 28}), Animal(3, {-2, 0, 28})};
    const auto shot = Choose(herd, Flat());
    ASSERT_TRUE(Found(shot));
    EXPECT_EQ(shot.entity, entt::entity{1});
    EXPECT_EQ(shot.in_view, 3u);
    EXPECT_LT(shot.camera.z, 20.0f);
}

TEST(WildlifeViewfinder, WalksAroundWhatHidesTheAnimal) {
    const std::vector animals{Animal(1, {0, 0, 20})};
    const auto open = Choose(animals, Flat());
    ASSERT_TRUE(Found(open));
    auto around = Flat();
    const Vec3 between = glm::mix(open.camera, open.target, 0.5f);
    const std::array trunk{
        WildlifeObstacle{.base = {between.x, 0, between.z}, .radius = 0.6f, .height = 8.0f}};
    around.obstacles = trunk;
    const auto moved = Choose(animals, around);
    ASSERT_TRUE(Found(moved));
    EXPECT_GT(glm::distance(moved.camera, open.camera), 0.5f);

    // Solid things that only collision knows about count as well.
    auto walled = Flat();
    walled.blocked = [](const Vec3& from, const Vec3&) {
        return from.x > -3.0f;
    };
    const auto left = Choose(animals, walled);
    ASSERT_TRUE(Found(left));
    EXPECT_LE(left.camera.x, -3.0f);
}

TEST(WildlifeViewfinder, SkipsAnAnimalThatCannotBeSeen) {
    // A pit: the ground around the nearest animal stands far above it.
    auto around = Flat();
    around.ground = [](float x, float z) {
        const float from_first = std::hypot(x, z - 20.0f);
        return from_first > 1.0f && from_first < 10.0f ? 8.0f : 0.0f;
    };
    const auto shot = Choose({Animal(1, {0, 0, 20}), Animal(2, {0, 0, 60})}, around);
    ASSERT_TRUE(Found(shot));
    EXPECT_EQ(shot.entity, entt::entity{2});
    EXPECT_FALSE(Found(Choose({Animal(1, {0, 0, 20})}, around)));
}

TEST(WildlifeViewfinder, KeepsItsAnimalAndSideWhileItWalks) {
    const auto first = Choose({Animal(1, {0, 0, 20}), Animal(2, {0, 0, 30})}, Flat());
    ASSERT_TRUE(Found(first));
    // The other animal is now the nearer one.
    const auto next = Choose({Animal(1, {0, 0, 24}), Animal(2, {0, 0, 10})}, Flat(), &first);
    ASSERT_TRUE(Found(next));
    EXPECT_EQ(next.entity, first.entity);
    EXPECT_NEAR(glm::distance(next.camera - next.target, first.camera - first.target), 0, 1e-2);

    const auto after = Choose({Animal(2, {0, 0, 10})}, Flat(), &next);
    ASSERT_TRUE(Found(after));
    EXPECT_EQ(after.entity, entt::entity{2});
}

TEST(WildlifeViewfinder, OnlyLivingDrawnAnimalsOfTheAskedSpeciesCount) {
    entt::registry registry;
    auto look = std::make_shared<WildlifeLook>();
    look->centre_height = 0.6f;
    const auto add = [&](std::uint16_t species, float x) {
        const auto entity = registry.create();
        registry.emplace<C::CreatureComponent>(entity).species_id = species;
        registry.emplace<C::TransformComponent>(entity).position = Vec3(x, 0, 0);
        registry.emplace<C::SkinnedMeshComponent>(entity);
        auto& motion = registry.emplace<WildlifeMotion>(entity);
        motion.look = look;
        motion.placed = true;
        motion.drawn_position = Vec3(x, 0, 0);
        return entity;
    };
    const auto first = add(1, 10);
    const auto second = add(2, 20);
    registry.get<C::CreatureComponent>(add(1, 5)).eaten = true;
    registry.remove<C::SkinnedMeshComponent>(add(1, 6)); // a distant animal has no model

    const auto all = DrawnWildlife(registry);
    ASSERT_EQ(all.size(), 2u);
    EXPECT_FLOAT_EQ(all[0].height, 1.2f);
    const auto asked = DrawnWildlife(registry, 2);
    ASSERT_EQ(asked.size(), 1u);
    EXPECT_EQ(asked[0].entity, second);
    EXPECT_NE(asked[0].entity, first);
    EXPECT_TRUE(DrawnWildlife(registry, 9).empty());
}

} // namespace
