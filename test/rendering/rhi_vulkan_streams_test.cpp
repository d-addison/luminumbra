// The buffers that passes keep and fill themselves, made and drawn without any OpenGL.
#include "../support/UniqueTempPath.h"
#include "luminumbra_client/rendering/passes/FoliagePass.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "rendering/rhi/FoliageDraw.h"
#include "rendering/rhi/ParticleDraw.h"
#include "synthetic_mesh_fixture.h"
#include "vulkan_scene_fixture.h"

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>

namespace {
using namespace VulkanTest;

class RhiVulkanStreams : public VulkanScene {
protected:
    using Half = std::array<std::uint16_t, 4>;
    using Sides = std::array<std::size_t, 2>;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanScene::SetUp());
        ASSERT_NO_FATAL_FAILURE(open_scene());
    }
    void TearDown() override {
        if (target)
            Rhi::PassResources::current()->release(target);
        close_scene();
        VulkanScene::TearDown();
    }

    // An empty lit image over the depth of an empty scene.
    void open_lit() {
        draw_scene();
        lit = image<Half>("lit", Rhi::StorageFormat::RGBA16F, {{}}, wide, high);
        target =
            Rhi::PassResources::current()->create_target({{&lit, 1}, pass.gbuffer().depth(), {}});
        ASSERT_TRUE(target);
        context.fullscreen.scene.target = target;
        context.point_lights = &lights;
        context.sun.direction = {0, -1, 0};
        context.sun.color = glm::vec3(1);
        context.sun.intensity = 1;
    }
    // How many texels of the left and of the right half hold something.
    template<class T>
    Sides covered(Rhi::TextureHandle from) {
        std::vector<T> texels(std::size_t{wide} * high);
        EXPECT_TRUE(Rhi::PassResources::current()->read(
            from, 0, std::as_writable_bytes(std::span(texels))));
        Sides result{};
        for (std::size_t i = 0; i < texels.size(); ++i)
            result[i % wide >= wide / 2] += texels[i] != T{};
        return result;
    }
    Sides solid() {
        return covered<float>(pass.gbuffer().depth());
    }

    Rhi::TextureHandle lit;
    Rhi::TargetHandle target;
    std::vector<PointLight> lights;
};

TEST_F(RhiVulkanStreams, DrawsTheParticlesOfEachFrame) {
    ASSERT_NO_FATAL_FAILURE(open_lit());
    ParticlePass particles;
    particles.init_shader(LUMINUMBRA_SOURCE_ROOT);
    particles.init_buffers();
    const auto show = [&](float x) {
        ParticlePass::EffectInstance spark;
        spark.record.pos[0] = x;
        spark.record.pos[2] = -4;
        spark.record.size = 1;
        std::ranges::fill(spark.record.color, std::uint8_t{255});
        particles.set_effect_instances({&spark, 1});
        particles.update(.016f);
        EXPECT_TRUE(Rhi::PassResources::current()->clear(lit, 0));
        return particles.execute(context, camera, {.cull_enabled = 1});
    };
    // Each frame fills the other half of the buffer. The third fills the first half again.
    for (const float x : {-4.f, 4.f, -4.f}) {
        SCOPED_TRACE(x);
        ASSERT_EQ(show(x), 1u);
        const auto [left, right] = covered<Half>(lit);
        EXPECT_GT(x < 0 ? left : right, 4u);
        EXPECT_EQ(x < 0 ? right : left, 0u);
    }
    particles.destroy_buffers();
    EXPECT_EQ(show(4), 0u);
    particles.reset_shader();
}

TEST_F(RhiVulkanStreams, DrawsThePlantsThatTheProcessorPlaced) {
    ASSERT_NO_FATAL_FAILURE(open_lit());
    FoliagePass plants;
    plants.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(plants.shader() && plants.shader()->IsValid());
    Rhi::FoliageBuffers buffers;
    buffers.init();
    const auto view = camera.GetViewMatrix();
    const auto projection = context.gbuffer_projection;
    DirectionalLight sun = context.sun;
    CloudRenderState clouds{};
    const auto show = [&](Rhi::GeometryHandle geometry) {
        const Rhi::FoliageDraw draw{
            .resources = *registry,
            .inputs = {context.fullscreen.scene, sun, {.3f, .3f, .3f}, {0, -1, 0}, {}, 0, clouds},
            .extent = {wide, high},
            .program = plants.shader()->handle(),
            .geometry = geometry,
            .view = view,
            .projection = projection,
            .camera = camera.Position,
            .time = 0,
            .sway_amplitude = 0,
            .sway_speed = 0,
            .fade_start = 50,
            .fade_end = 100,
            .cull_enabled = false,
            .instance_limit = 1};
        // Without the plants of the frame before, whose depth would hide the new ones.
        draw_scene();
        EXPECT_TRUE(Rhi::PassResources::current()->clear(lit, 0));
        return Rhi::current_device().graphics().draw_foliage(draw).draws;
    };
    for (const float x : {-4.f, 4.f}) {
        SCOPED_TRACE(x);
        Rhi::FoliageInstance blade{};
        blade.pos[0] = x;
        blade.pos[1] = -1;
        blade.pos[2] = -4;
        blade.size[0] = 1;
        blade.size[1] = 2;
        std::ranges::fill(blade.color, Luminumbra::u8{200});
        ASSERT_EQ(buffers.upload({&blade, 1}), 1u);
        ASSERT_EQ(show(buffers.handle()), 1u);
        const auto [left, right] = covered<Half>(lit);
        EXPECT_GT(x < 0 ? left : right, 4u);
        EXPECT_EQ(x < 0 ? right : left, 0u);
    }
    const auto gone = buffers.handle();
    buffers.reset();
    EXPECT_EQ(show(gone), 0u);
    plants.reset_shader();
}

TEST_F(RhiVulkanStreams, DrawsActorsInTheirPose) {
    Luminumbra::TestSupport::ScopedTempFile asset{"vulkan-pose-", ".lmesh"};
    luminumbra::test::WriteTwoBoneMesh(asset.Path());
    const auto actor = entities.create();
    entities.emplace<Components::TransformComponent>(actor).position = {-4, 0, -4};
    auto& mesh = entities.emplace<Components::SkinnedMeshComponent>(actor);
    mesh.meshPath = asset.Path().filename().string();
    mesh.materialId = 17;
    auto& palette =
        entities.emplace<luminumbra::animation::AnimationPlayerComponent>(actor).palette;
    palette.assign(32, 0);
    for (std::size_t i = 0; i < 16; i += 5)
        palette[i] = palette[i + 16] = 1;
    pass.prepare_meshes(entities, asset.Path().parent_path(), UploadPresentation::Settled);

    draw_scene();
    const auto before = solid();
    EXPECT_GT(before[0], 4u);
    EXPECT_EQ(before[1], 0u);
    palette[12] = palette[28] = 8; // Both bones carry the body to the other side.
    draw_scene();
    const auto after = solid();
    EXPECT_EQ(after[0], 0u);
    EXPECT_GT(after[1], 4u);
}

// The world's authored models go through a pass that the scene pass makes on its own.
TEST_F(RhiVulkanStreams, DrawsAuthoredModels) {
    const auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "card";
    mesh->vertices = {{{-1, -1, 0}, {0, 0, 1}, {0, 0}},
                      {{1, -1, 0}, {0, 0, 1}, {1, 0}},
                      {{1, 1, 0}, {0, 0, 1}, {1, 1}},
                      {{-1, 1, 0}, {0, 0, 1}, {0, 1}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    const auto material = std::make_shared<StaticMaterial>();
    material->identity = "plain";
    StaticDraw card;
    card.key = {"instance", "node", 0};
    card.mesh = mesh;
    card.material = material;
    for (const std::size_t i : {0, 5, 10, 15})
        card.model[i] = 1;
    for (const std::size_t i : {0, 4, 8})
        card.normal[i] = 1;
    card.model[12] = -2;
    card.model[14] = -4;
    auto models = std::make_shared<StaticDrawSnapshot>();
    models->revision = 1;
    models->draws.push_back(card);
    RenderViewDescription eye;
    eye.width = wide;
    eye.height = high;
    eye.revision = 1;
    eye.near_plane = 1;
    eye.far_plane = 9;
    const auto lens = glm::orthoRH_ZO(-4., 4., -2., 2., 9., 1.);
    std::copy_n(glm::value_ptr(lens), 16, eye.projection.begin());
    const auto view = RenderView::Validate(eye);
    input.authored_view = &view;
    input.authored_draws = models;

    draw_scene();
    const auto [left, right] = solid();
    EXPECT_GT(left, 100u);
    EXPECT_EQ(right, 0u);
}
} // namespace
