// How animals and ants look in normal play: clip choice, facing, newborns, the
// dead and the ant trail, plus the promise that none of it writes simulation state.

#include "game/WildlifePresentation.h"
#include "luminumbra_common/ai/CreatureReproductionSystem.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/DecayComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

namespace {
namespace C = Luminumbra::Components;
using namespace Luminumbra::Client;
using Luminumbra::Vec2;
using Luminumbra::Vec3;
using luminumbra::animation::AnimationPlayerComponent;

constexpr float kFrame = 1.0f / 60.0f;

const std::filesystem::path& SourceRoot() {
    static const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    return root;
}

class WildlifePresentation : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(LoadWildlifeRig(SourceRoot(), kWildlifeModels.front(), rig));
        std::vector<std::string> errors;
        species.LoadFromDirectory(SourceRoot() / "data/common/creatures/species", errors);
        ASSERT_GT(species.size(), 0u);
    }

    entt::entity AddCreature() {
        const auto entity = registry.create();
        registry.emplace<C::CreatureComponent>(entity).species_id =
            species.all().front().species_id();
        registry.emplace<C::TransformComponent>(entity).position = Vec3(4.0f, 2.0f, 6.0f);
        return entity;
    }

    entt::entity AddDressed() {
        const auto entity = AddCreature();
        AttachWildlifeModel(registry, entity, species.all().front(), rig, 0.25f);
        return entity;
    }

    // The simulation moves an animal at 30 Hz while frames arrive at 60 Hz.
    template<typename Each>
    void Walk(entt::entity entity, Vec2 velocity, int frames, Each each) {
        for (int frame = 0; frame < frames; ++frame) {
            if (frame % 2 == 0) {
                auto& position = registry.get<C::TransformComponent>(entity).position;
                position.x += velocity.x / 30.0f;
                position.z += velocity.y / 30.0f;
            }
            UpdateWildlifePresentation(registry, kFrame);
            each();
        }
    }
    void Walk(entt::entity entity, Vec2 velocity, int frames) {
        Walk(entity, velocity, frames, [] {});
    }

    GaitRig rig;
    luminumbra::ai::CreatureSpeciesRegistry species;
    entt::registry registry;
};

// Where a model-space point is drawn in the world.
Vec3 DrawnPoint(const entt::registry& registry, entt::entity entity, Vec3 local) {
    const auto& transform = registry.get<C::TransformComponent>(entity);
    const auto& offset = registry.get<C::SkinnedMeshComponent>(entity).drawOffset;
    return transform.position +
           transform.rotation * Vec3(offset * glm::vec4(local * transform.scale, 1.0f));
}
} // namespace

TEST(WildlifeRigLoad, ReportsAnUnusableRigInsteadOfReturningAPartialOne) {
    GaitRig rig;
    WildlifeModel model = kWildlifeModels.front();
    EXPECT_FALSE(LoadWildlifeRig(SourceRoot() / "no-such-root", model, rig));
    model.walk_clip = "data/models/creatures/grovestrider/missing.lanim";
    EXPECT_FALSE(LoadWildlifeRig(SourceRoot(), model, rig));
    EXPECT_TRUE(rig.skeleton.joints.empty());
}

TEST_F(WildlifePresentation, PicksTheClipFromSpeedAndBlendsBetweenThem) {
    const auto entity = AddDressed();
    const auto& motion = registry.get<WildlifeMotion>(entity);
    Walk(entity, Vec2(0.0f), 30);
    EXPECT_FALSE(motion.walking);
    EXPECT_EQ(motion.walk_weight, 0.0f);

    float previous = 0.0f;
    float largest_step = 0.0f;
    Walk(entity, Vec2(1.3f, 0.0f), 90, [&] {
        largest_step = std::max(largest_step, std::abs(motion.walk_weight - previous));
        previous = motion.walk_weight;
    });
    EXPECT_TRUE(motion.walking);
    EXPECT_EQ(motion.walk_weight, 1.0f);
    EXPECT_LE(largest_step, kFrame / kClipBlendSeconds + 1e-4f);

    Walk(entity, Vec2(0.0f), 120);
    EXPECT_FALSE(motion.walking);
    EXPECT_EQ(motion.walk_weight, 0.0f);
}

TEST_F(WildlifePresentation, HoveringAtTheThresholdDoesNotFlickerBetweenClips) {
    const auto entity = AddDressed();
    const auto& motion = registry.get<WildlifeMotion>(entity);
    Walk(entity, Vec2(0.6f, 0.0f), 90);
    ASSERT_TRUE(motion.walking);
    int switches = 0;
    bool previous = motion.walking;
    for (int repeat = 0; repeat < 20; ++repeat) {
        const float speed = kWalkStartSpeed + (repeat % 2 == 0 ? 0.1f : -0.1f);
        Walk(entity, Vec2(speed, 0.0f), 30, [&] {
            switches += motion.walking != previous;
            previous = motion.walking;
        });
    }
    EXPECT_EQ(switches, 0);
}

TEST_F(WildlifePresentation, WalkingAnimatesTheLegsAndFacesThePath) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(1.0f, 0.0f), 90);
    const auto before = registry.get<AnimationPlayerComponent>(entity).palette;
    ASSERT_EQ(before.size(), rig.skeleton.joints.size() * 16);
    Walk(entity, Vec2(1.0f, 0.0f), 12);
    const auto& after = registry.get<AnimationPlayerComponent>(entity).palette;
    float moved = 0.0f;
    for (std::size_t value = 0; value < after.size(); ++value)
        moved = std::max(moved, std::abs(after[value] - before[value]));
    EXPECT_GT(moved, 0.05f);

    const Vec3 nose =
        DrawnPoint(registry, entity, Vec3(0, 0, 1)) - DrawnPoint(registry, entity, Vec3(0));
    EXPECT_NEAR(nose.x, 1.0f, 0.02f);
    EXPECT_NEAR(nose.z, 0.0f, 0.05f);
}

TEST_F(WildlifePresentation, NeverWritesSimulationState) {
    const auto entity = AddDressed();
    auto& transform = registry.get<C::TransformComponent>(entity);
    transform.rotation = glm::angleAxis(0.7f, Vec3(0.0f, 1.0f, 0.0f));
    const auto rotation = transform.rotation;
    const auto scale = transform.scale;
    Vec3 expected = transform.position;
    for (int frame = 0; frame < 120; ++frame) {
        expected.x += 0.02f;
        transform.position = expected;
        UpdateWildlifePresentation(registry, kFrame);
        ASSERT_EQ(transform.position, expected);
        ASSERT_EQ(transform.rotation, rotation);
        ASSERT_EQ(transform.scale, scale);
    }
    // The tick-driven sampler skips a player without a clip, so it cannot fight the blend.
    EXPECT_EQ(registry.get<AnimationPlayerComponent>(entity).clip, nullptr);
}

TEST_F(WildlifePresentation, ATeleportIsNotAWalk) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(0.0f), 10);
    registry.get<C::TransformComponent>(entity).position += Vec3(40.0f, 0.0f, 0.0f);
    UpdateWildlifePresentation(registry, kFrame);
    const auto& motion = registry.get<WildlifeMotion>(entity);
    EXPECT_FALSE(motion.walking);
    EXPECT_EQ(motion.drawn_position, registry.get<C::TransformComponent>(entity).position);
}

TEST_F(WildlifePresentation, PausingHoldsThePose) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(1.0f, 0.0f), 60);
    const auto motion = registry.get<WildlifeMotion>(entity);
    for (int frame = 0; frame < 30; ++frame)
        UpdateWildlifePresentation(registry, 0.0f);
    const auto& held = registry.get<WildlifeMotion>(entity);
    EXPECT_EQ(held.walk_time, motion.walk_time);
    EXPECT_EQ(held.walk_weight, motion.walk_weight);
    EXPECT_EQ(held.yaw, motion.yaw);
}

TEST_F(WildlifePresentation, DressesOnlyLivingNewborns) {
    const auto newborn = AddCreature();
    registry.emplace<luminumbra::ai::ReproductionBorn>(newborn);
    const auto dead = AddCreature();
    registry.emplace<luminumbra::ai::ReproductionBorn>(dead);
    registry.emplace<C::MortalComponent>(dead).dead = 1;
    const auto other = AddCreature(); // a creature some other system owns
    EXPECT_EQ(DressNewbornWildlife(registry, species, rig), 1u);
    ASSERT_TRUE((registry.all_of<C::SkinnedMeshComponent, WildlifeMotion>(newborn)));
    EXPECT_EQ(registry.get<C::SkinnedMeshComponent>(newborn).meshPath,
              kWildlifeModels.front().mesh);
    EXPECT_FALSE(registry.all_of<C::SkinnedMeshComponent>(dead));
    EXPECT_FALSE(registry.all_of<C::SkinnedMeshComponent>(other));
    EXPECT_EQ(DressNewbornWildlife(registry, species, rig), 0u);
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_FALSE(registry.get<AnimationPlayerComponent>(newborn).palette.empty());
}

TEST_F(WildlifePresentation, RegionalModelsFollowPromotionAndDemotion) {
    const auto entity = AddCreature();
    registry.emplace<C::CreatureRegionComponent>(entity);
    registry.emplace<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Coarse;
    const auto ambient = AddCreature();
    std::size_t cursor = 0;
    DressRegionalWildlife(registry, species, rig, cursor);
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(entity));

    registry.get<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Full;
    DressRegionalWildlife(registry, species, rig, cursor);
    ASSERT_TRUE(registry.all_of<WildlifeMotion>(entity));
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(ambient));
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_FALSE(registry.get<AnimationPlayerComponent>(entity).palette.empty());

    registry.get<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Coarse;
    DressRegionalWildlife(registry, species, rig, cursor);
    EXPECT_FALSE((registry.any_of<WildlifeMotion, C::SkinnedMeshComponent>(entity)));
    EXPECT_FALSE(registry.any_of<AnimationPlayerComponent>(entity));
}

TEST_F(WildlifePresentation, ADistantNewbornIsNotDrawn) {
    const auto entity = AddCreature();
    registry.emplace<luminumbra::ai::ReproductionBorn>(entity);
    registry.emplace<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Coarse;
    EXPECT_EQ(DressNewbornWildlife(registry, species, rig), 0u);
    registry.get<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Full;
    EXPECT_EQ(DressNewbornWildlife(registry, species, rig), 1u);
}

TEST_F(WildlifePresentation, AFinishedRegionalCarcassStaysHidden) {
    const auto entity = AddCreature();
    registry.emplace<C::CreatureRegionComponent>(entity);
    registry.emplace<C::DecayComponent>(entity).fully_decomposed = true;
    std::size_t cursor = 0;
    DressRegionalWildlife(registry, species, rig, cursor);
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(entity));
}

TEST_F(WildlifePresentation, RegionalDressingIsBoundedAndReachesEveryAnimal) {
    const std::size_t count = kRegionalDressBudget + 10;
    for (std::size_t i = 0; i < count; ++i)
        registry.emplace<C::CreatureRegionComponent>(AddCreature());
    std::size_t cursor = 0;
    DressRegionalWildlife(registry, species, rig, cursor);
    EXPECT_EQ(registry.storage<WildlifeMotion>().size(), kRegionalDressBudget);
    DressRegionalWildlife(registry, species, rig, cursor);
    EXPECT_EQ(registry.storage<WildlifeMotion>().size(), count);
}

TEST_F(WildlifePresentation, TheDeadLieDownSinkAndDisappear) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(0.0f), 5);
    registry.emplace<C::MortalComponent>(entity).dead = 1;
    auto& decay = registry.emplace<C::DecayComponent>(entity);
    decay.decay_duration = 900;
    Walk(entity, Vec2(0.0f), 60);
    const Vec3 up =
        DrawnPoint(registry, entity, Vec3(0, 1, 0)) - DrawnPoint(registry, entity, Vec3(0));
    EXPECT_NEAR(up.y, 0.0f, 0.01f);
    const float lying = DrawnPoint(registry, entity, Vec3(0)).y;
    decay.decay_ticks = 900;
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_LT(DrawnPoint(registry, entity, Vec3(0)).y, lying - 0.5f);
    decay.fully_decomposed = true;
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_TRUE(registry.valid(entity));
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(entity));
    EXPECT_TRUE(registry.all_of<C::CreatureComponent>(entity));
}

TEST(AntTrail, AntsWalkSmoothlyBothWaysAndSpreadOut) {
    const Vec2 nest(0.0f);
    const Vec2 food(12.0f, 5.0f);
    constexpr std::size_t kCount = 24;
    for (std::size_t ant = 0; ant < kCount; ++ant) {
        bool out = false;
        bool back = false;
        auto previous = AntPoseAt(0.0, ant, kCount, nest, food);
        for (int frame = 1; frame < 60 * 60; ++frame) {
            const auto pose = AntPoseAt(frame / 60.0, ant, kCount, nest, food);
            ASSERT_LT(glm::distance(pose.position, previous.position), 0.03f) << ant;
            ASSERT_NEAR(glm::length(pose.heading), 1.0f, 1e-3f);
            (pose.laden ? back : out) = true;
            previous = pose;
        }
        EXPECT_TRUE(out && back);
        for (std::size_t other = 0; other < ant; ++other)
            EXPECT_GT(glm::distance(AntPoseAt(3.0, ant, kCount, nest, food).position,
                                    AntPoseAt(3.0, other, kCount, nest, food).position),
                      0.05f);
    }
    const auto still = AntPoseAt(1.0, 0, 1, nest, nest); // no food left
    EXPECT_TRUE(std::isfinite(still.position.x) && std::isfinite(still.heading.x));
}

TEST(AntTrail, MeshIsBoundedCulledAndLeavesTheColonyAlone) {
    entt::registry registry;
    for (int ant = 0; ant < 24; ++ant) {
        const auto entity = registry.create();
        auto& forager = registry.emplace<C::ForagerComponent>(entity);
        forager.home_x = forager.home_z = 10;
        forager.cell_x = 12;
        registry.emplace<C::TransformComponent>(entity).scale = Vec3(0.2f);
    }
    auto& food = registry.emplace<C::FoodSourceComponent>(registry.create());
    food.cell_x = 20;
    food.cell_z = 10;
    const auto to_world = [](int x, int z) {
        return Vec2(static_cast<float>(x), static_cast<float>(z));
    };
    const auto ground = [](Vec2) {
        return 3.0f;
    };
    const auto near = BuildAntMesh(registry, 5.0, Vec3(10, 4, 10), to_world, ground);
    ASSERT_FALSE(near.vertices.empty());
    EXPECT_LE(near.vertices.size(), 24u * 4u * 6u);
    EXPECT_EQ(near.indices.size() % 3, 0u);
    for (const auto index : near.indices)
        ASSERT_LT(index, near.vertices.size());
    for (const auto& vertex : near.vertices) {
        EXPECT_GE(vertex.pos.y, 3.0f);
        EXPECT_LT(vertex.pos.y, 3.5f);
    }
    EXPECT_TRUE(BuildAntMesh(registry, 5.0, Vec3(200, 4, 10), to_world, ground).vertices.empty());
    for (const auto entity : registry.view<C::ForagerComponent>()) {
        EXPECT_EQ(registry.get<C::ForagerComponent>(entity).cell_x, 12);
        EXPECT_EQ(registry.get<C::TransformComponent>(entity).position, Vec3(0.0f));
    }
}
