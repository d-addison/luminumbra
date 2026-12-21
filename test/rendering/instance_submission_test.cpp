#include "luminumbra_common/components/CoreComponents.h"
#include "rendering/FarLodSystem.h"
#include "rendering/Mesh.h"
#include "rhi_7g_fixture.h"

#include <algorithm>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;

TEST(InstanceCullingGl, DenseSceneUsesOnlyIndirectMaterialBinsAndMatchesFallback) {
    luminumbra_shieldrt::HiddenGlContext context("instance-submission");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    TestSupport::DeferredScene scene(capture);
    scene.ctx.screen_width = 512;
    scene.ctx.screen_height = 256;
    scene.ctx.taau_jitter_ndc = {};
    scene.resize(1);
    scene.camera.Position = {0, 0, 0};
    scene.select(FarWorldMode::Legacy);
    scene.ctx.lod_view = LodView::FromProjection(256.f, scene.ctx.gbuffer_projection[1][1]);
    scene.input.capture_instance_counts = true;
    const std::string key = "procgen://instance_fixture";
    scene.pass.register_cached_mesh(
        key,
        MeshLoader::CreateFromArrays({{{-.05f, -.05f, 0}, {0, 0, 1}, {0, 0}},
                                      {{.05f, -.05f, 0}, {0, 0, 1}, {1, 0}},
                                      {{0, .05f, 0}, {0, 0, 1}, {.5f, 1}}},
                                     {0, 1, 2}));
    constexpr u32 population = 8192;
    for (u32 i = 0; i < population; ++i) {
        const auto entity = scene.entities.create();
        auto& transform = scene.entities.emplace<Components::TransformComponent>(entity);
        transform.position = {(static_cast<float>(i % 128) - 63.5f) * .125f,
                              (static_cast<float>(i / 128) - 31.5f) * .125f,
                              -4};
        auto& mesh = scene.entities.emplace<Components::StaticMeshComponent>(entity);
        mesh.meshPath = key;
        mesh.materialId = i % 128 < 64 ? 17u : 23u;
    }
    const auto frame = [&] {
        ++scene.ctx.frame_index;
        const auto stats = scene.pass.execute(scene.ctx, scene.entities, scene.input, {});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        return stats.instances;
    };
    const auto first = frame();
    ASSERT_TRUE(first.has_readback);
    EXPECT_EQ(first.completed.visible, population);
    EXPECT_EQ(first.completed.tested, 0u);
    const auto second = frame();
    ASSERT_TRUE(second.has_readback);
    EXPECT_EQ(second.source_frame, scene.ctx.frame_index);
    EXPECT_EQ(second.candidates, population);
    EXPECT_EQ(second.completed.tested, population);
    EXPECT_EQ(second.completed.visible, population);
    EXPECT_EQ(second.completed.occluded, 0u);
    EXPECT_EQ(second.indirect_calls, 2u);
    EXPECT_EQ(second.direct_calls, 0u);
    const auto indirect = scene.record("indirect");
    EXPECT_GT(std::ranges::max(indirect.depth), 0.f);
    // Each triangle owns a separate four-by-four pixel cell. Verify that
    // every base instance reached rasterization in its own material bin.
    for (u32 i = 0; i < population; ++i) {
        const auto x = 4 * (i % 128);
        const auto y = 4 * (i / 128);
        const auto material = i % 128 < 64 ? 17u : 23u;
        bool visible = false;
        for (u32 row = y; row < y + 4; ++row) {
            for (u32 col = x; col < x + 4; ++col) {
                const auto pixel = row * scene.width + col;
                visible |= indirect.depth[pixel] > 0.f && indirect.normal[pixel][3] == material;
            }
        }
        ASSERT_TRUE(visible) << i;
    }
    scene.input.gpu_instances = false;
    const auto cold = frame();
    ASSERT_TRUE(cold.has_readback);
    EXPECT_EQ(cold.completed.tested, 0u);
    const auto reference = frame();
    ASSERT_TRUE(reference.has_readback);
    EXPECT_EQ(reference.completed.visible, second.completed.visible);
    EXPECT_EQ(reference.completed.tested, second.completed.tested);
    EXPECT_EQ(reference.completed.frustum, second.completed.frustum);
    EXPECT_EQ(reference.completed.occluded, second.completed.occluded);
    EXPECT_EQ(reference.direct_calls, 2u);
    EXPECT_EQ(reference.indirect_calls, 0u);
    EXPECT_EQ(scene.record("reference").depth, indirect.depth);
    scene.input.capture_instance_counts = false;
    const auto fallback = frame();
    EXPECT_EQ(fallback.indirect_calls, 0u);
    EXPECT_EQ(fallback.direct_calls, 2u);
    const auto cpu = scene.record("fallback");
    EXPECT_EQ(cpu.depth, indirect.depth);
    EXPECT_EQ(cpu.normal, indirect.normal);
    EXPECT_EQ(cpu.albedo, indirect.albedo);
}
} // namespace
