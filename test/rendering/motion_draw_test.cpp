#include "../support/UniqueTempPath.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "rendering/Mesh.h"
#include "rhi_7g_fixture.h"
#include "synthetic_mesh_fixture.h"

#include <glm/packing.hpp>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Transform = Components::TransformComponent;
using Player = luminumbra::animation::AnimationPlayerComponent;

struct MotionScene : TestSupport::DeferredScene {
    explicit MotionScene(TestSupport::MigrationCapture& output, unsigned scale)
        : DeferredScene(output) {
        resize(scale);
        camera.Position = {0, 0, 0};
        camera.Up = {0, 1, 0};
        select(FarWorldMode::Legacy);
        ctx.prev_view_proj = camera.GetProjectionMatrix(64, 32) * camera.GetViewMatrix();
    }

    Pixels draw(const std::string& label, glm::vec2 jitter, bool frozen = false) {
        ctx.taau_jitter_ndc = jitter;
        ctx.frozen_replay = frozen;
        const auto stats = pass.execute(ctx, entities, input, {});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        return record(label);
    }

    void check(const Pixels& pixels, unsigned x, glm::vec2 expected) const {
        const auto index = width * (height / 2) + x;
        ASSERT_GT(pixels.depth[index], 0.f);
        ASSERT_LE(pixels.depth[index], 1.f);
        const auto halves = pixels.motion[index];
        const auto actual = glm::unpackHalf2x16(u32{halves[0]} | (u32{halves[1]} << 16));
        if (expected == glm::vec2(0)) {
            EXPECT_EQ(actual, expected);
        } else {
            EXPECT_NEAR(actual.x, expected.x, 1.f / 16.f);
            EXPECT_NEAR(actual.y, expected.y, 1.f / 16.f);
        }
    }
};

TEST(MotionHistoryGl, RigidUsesLastRenderedModelAtHalfScaleAndRejectsReusedEntity) {
    luminumbra_shieldrt::HiddenGlContext context("rigid-motion");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    MotionScene scene(output, 2);
    const std::string key = "procgen://motion_quad";
    scene.pass.register_cached_mesh(key,
                                    MeshLoader::CreateFromArrays({{{-2, -2, 0}, {0, 0, 1}, {0, 0}},
                                                                  {{2, -2, 0}, {0, 0, 1}, {1, 0}},
                                                                  {{2, 2, 0}, {0, 0, 1}, {1, 1}},
                                                                  {{-2, 2, 0}, {0, 0, 1}, {0, 1}}},
                                                                 {0, 1, 2, 0, 2, 3}));
    const auto spawn = [&] {
        const auto entity = scene.entities.create();
        scene.entities.emplace<Transform>(entity).position = {0, 0, -4};
        scene.entities.emplace<Components::StaticMeshComponent>(entity).meshPath = key;
        return entity;
    };
    const auto actor = spawn();
    scene.check(scene.draw("initial", {.012f, -.02f}), 16, glm::vec2(0));
    scene.check(scene.draw("stationary", {-.025f, .03f}), 16, glm::vec2(0));
    // A simulation update that never reaches the G-buffer cannot own the next vector.
    scene.entities.patch<Transform>(actor, [](auto& t) { t.position.x = -3.f; });
    ASSERT_EQ(scene.pass.prepare_static_props(scene.entities), 1u);
    scene.ctx.world_tick += 8;
    scene.entities.patch<Transform>(actor, [](auto& t) { t.position = {.75f, .375f, -4}; });
    // 90 degree vertical FOV, eight render pixels per half-height, four units away.
    scene.check(scene.draw("translated", {.02f, -.01f}), 16, {-1.5f, .75f});
    scene.check(scene.draw("translated_replay", {.02f, -.01f}, true), 16, {-1.5f, .75f});
    scene.check(scene.draw("duplicate", {-.01f, .02f}), 16, glm::vec2(0));
    scene.entities.destroy(actor);
    const auto replacement = spawn();
    ASSERT_EQ(entt::to_entity(actor), entt::to_entity(replacement));
    ASSERT_NE(actor, replacement);
    scene.check(scene.draw("reused", glm::vec2(0)), 16, glm::vec2(0));
    // A pool gives the same entity to another prop between two draws. The new
    // prop never moved, so it must not get the vector between the two places.
    scene.entities.remove<Components::StaticMeshComponent, Transform>(replacement);
    scene.entities.emplace<Transform>(replacement).position = {.75f, .375f, -4};
    scene.entities.emplace<Components::StaticMeshComponent>(replacement).meshPath = key;
    scene.check(scene.draw("pooled", glm::vec2(0)), 16, glm::vec2(0));
    scene.camera.Position.x = .5f;
    scene.check(scene.draw("camera", {-.02f, .01f}), 16, {1.f, 0});
}

std::vector<float> TwoTranslations(float root, float wing) {
    std::vector<float> palette(32);
    for (std::size_t i = 0; i < 16; i += 5)
        palette[i] = palette[i + 16] = 1.f;
    palette[12] = root;
    palette[28] = wing;
    return palette;
}

TEST(MotionHistoryGl, SkinnedPreviousBonesSurviveReorderedDrawsAndFrozenReplay) {
    luminumbra_shieldrt::HiddenGlContext context("skinned-motion");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    TestSupport::ScopedTempFile asset{"motion-skin-", ".lmesh"};
    luminumbra::test::WriteTwoBoneMesh(asset.Path());
    MotionScene scene(output, 1);
    scene.pass.init_skinned_mesh(scene.input.root_path);
    ASSERT_TRUE(scene.resources.reserve_palette_history(2));
    const auto baseline = scene.resources.history_storage();
    const auto left = scene.entities.create();
    const auto right = scene.entities.create();
    const auto attach = [&](entt::entity actor, float y, std::vector<float> palette) {
        scene.entities.emplace<Transform>(actor).position = {actor == left ? -6.f : -2.f, y, -4};
        auto& mesh = scene.entities.emplace<Components::SkinnedMeshComponent>(actor);
        mesh.meshPath = asset.Path().filename().string();
        scene.entities.emplace<Player>(actor).palette = std::move(palette);
    };
    attach(left, .25f, TwoTranslations(0, .5f));
    attach(right, 0, TwoTranslations(-.5f, -.5f));
    scene.pass.prepare_meshes(
        scene.entities, asset.Path().parent_path(), UploadPresentation::Settled);
    const auto first = scene.draw("posed", {.01f, -.02f});
    scene.check(first, 24, glm::vec2(0));
    scene.check(first, 40, glm::vec2(0));

    ASSERT_EQ(scene.resources.palette_slots().size(), 2u);
    const auto firstEntity = scene.resources.palette_slots().front().entity;
    // Reverse all component pools without changing either versioned entity.
    // The first current upload now occupies the other actor's old slot.
    for (const auto actor : {left, right})
        scene.entities.remove<Transform, Components::SkinnedMeshComponent, Player>(actor);
    const auto rest = TwoTranslations(0, 0);
    attach(right, 0, rest);
    attach(left, 0, rest);
    const auto frame = scene.draw("rest", glm::vec2(0));
    ASSERT_EQ(scene.resources.palette_slots().size(), 2u);
    EXPECT_NE(scene.resources.palette_slots().front().entity, firstEntity);
    // The local quad spans x=3..5. Pixel centre 24.5 is 9/16 across the
    // left quad. Its wing weight interpolates from 32/255 to 191/255.
    const float wing = (32.f + 159.f * (9.f / 16.f)) / 255.f;
    scene.check(frame, 24, {2.f * wing, -1.f});
    scene.check(frame, 40, {-2.f, 0});
    const auto replay = scene.draw("replay", glm::vec2(0), true);
    EXPECT_EQ(frame.motion, replay.motion);
    const auto held = scene.draw("held", {-.015f, .013f});
    scene.check(held, 24, glm::vec2(0));
    scene.check(held, 40, glm::vec2(0));
    EXPECT_EQ(scene.entities.get<Player>(left).palette, rest);
    EXPECT_EQ(scene.entities.get<Player>(right).palette, rest);
    scene.entities.destroy(right);
    const auto replacement = scene.entities.create();
    ASSERT_EQ(entt::to_entity(right), entt::to_entity(replacement));
    ASSERT_NE(right, replacement);
    attach(replacement, 0, TwoTranslations(.5f, .5f));
    scene.check(scene.draw("replacement", {.01f, .02f}), 40, glm::vec2(0));
    EXPECT_EQ(scene.resources.history_storage(), baseline);
}
} // namespace
