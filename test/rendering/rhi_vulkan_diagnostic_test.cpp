// Diagnostic captures on Vulkan: which draw owns each pixel, and the images beside it.
#include "luminumbra_client/rendering/DiagnosticDrawTable.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "rendering/rhi/DiagnosticTargets.h"
#include "vulkan_scene_fixture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;

class RhiVulkanDiagnostic : public VulkanTest::VulkanScene {
protected:
    static constexpr DiagnosticExtent extent{wide, high};

    // How many pixels each draw owns. Every one of them must be in the table.
    static std::map<u32, unsigned> owners(const std::vector<DiagnosticId>& pixels,
                                          const DiagnosticDrawTable& table,
                                          DiagnosticPass pass) {
        std::map<u32, unsigned> result;
        for (const auto& pixel : pixels) {
            if (pixel == DiagnosticId{})
                continue;
            const auto* known = table.resolve(pixel[0]);
            EXPECT_TRUE(known && *known == pixel) << "draw " << pixel[0];
            EXPECT_EQ(pixel[3] >> 8, static_cast<u32>(pass));
            ++result[pixel[0]];
        }
        return result;
    }
};

TEST_F(RhiVulkanDiagnostic, NamesTheOwnerOfEachScenePixel) {
    ASSERT_NO_FATAL_FAILURE(open_scene());
    const auto prop = [&](const char* key, float x, unsigned material) {
        pass.register_cached_mesh(key,
                                  MeshLoader::CreateFromArrays({{{-1, -1, 0}, {0, 0, 1}, {0, 0}},
                                                                {{1, -1, 0}, {0, 0, 1}, {1, 0}},
                                                                {{1, 1, 0}, {0, 0, 1}, {1, 1}},
                                                                {{-1, 1, 0}, {0, 0, 1}, {0, 1}}},
                                                               {0, 1, 2, 0, 2, 3}));
        const auto entity = entities.create();
        entities.emplace<Components::TransformComponent>(entity).position = {x, 0, -4};
        auto& mesh = entities.emplace<Components::StaticMeshComponent>(entity);
        mesh.meshPath = key;
        mesh.materialId = material;
    };
    prop("procgen://left", -3, 17);
    prop("procgen://right", 3, 18);

    ASSERT_TRUE(Rhi::diagnostic_readback_supported(extent));
    Rhi::DiagnosticTargets targets;
    DiagnosticDrawTable table;
    // The second capture must not find anything of the first.
    for (int frame = 0; frame < 2; ++frame) {
        SCOPED_TRACE(frame);
        table.clear();
        ASSERT_TRUE(targets.ensure(true, extent));
        EXPECT_EQ(targets.texture(), 0u);
        {
            GBufferDiagnosticCapture capture(targets, table);
            draw_scene();
            capture.detach();
            EXPECT_TRUE(capture.complete());
            EXPECT_TRUE(capture.snapshot_ready());
        }
        Rhi::DiagnosticSource source(pass.gbuffer(), targets, extent);
        constexpr std::size_t count = std::size_t{wide} * high;
        std::vector<DiagnosticId> ids(count);
        std::vector<float> depth(count), material(count), normal(count * 3), albedo(count * 3);
        ASSERT_TRUE(source.read_ids(ids));
        ASSERT_TRUE(source.read_aov(DiagnosticAov::Depth, depth));
        ASSERT_TRUE(source.read_aov(DiagnosticAov::Material, material));
        ASSERT_TRUE(source.read_aov(DiagnosticAov::Normal, normal));
        ASSERT_TRUE(source.read_aov(DiagnosticAov::Albedo, albedo));
        EXPECT_FALSE(source.read_aov(DiagnosticAov::Depth, albedo)) << "of another size";

        const auto found = owners(ids, table, DiagnosticPass::GBuffer);
        ASSERT_EQ(found.size(), 2u) << table.json();
        std::map<u32, float> materials;
        for (std::size_t i = 0; i < count; ++i) {
            const bool drawn = ids[i] != DiagnosticId{};
            ASSERT_EQ(drawn, depth[i] > 0) << "pixel " << i;
            if (!drawn)
                continue;
            const bool right = i % wide >= wide / 2;
            ASSERT_EQ(material[i], right ? 18.f : 17.f) << "pixel " << i;
            const auto [known, added] = materials.try_emplace(ids[i][0], material[i]);
            ASSERT_EQ(known->second, material[i]) << "one draw on both sides";
            ASSERT_NEAR(normal[i * 3 + 2], 1, .02f);
            ASSERT_GT(albedo[i * 3] + albedo[i * 3 + 1] + albedo[i * 3 + 2], 0);
        }
    }

    // An ordinary frame afterwards leaves the plane alone.
    std::vector<DiagnosticId> before(std::size_t{wide} * high), after(before.size());
    Rhi::DiagnosticSource source(pass.gbuffer(), targets, extent);
    ASSERT_TRUE(source.read_ids(before));
    entities.clear();
    draw_scene();
    ASSERT_TRUE(source.read_ids(after));
    EXPECT_EQ(before, after);

    EXPECT_TRUE(targets.reset());
    EXPECT_FALSE(source.read_ids(after)) << "there is no plane any more";
    close_scene();
}

// Particles write two images. The identities go to the seventh output, so the ones between
// stay empty.
TEST_F(RhiVulkanDiagnostic, NamesTheParticlesInFrontOfTheScene) {
    using Rhi::StorageFormat;
    ASSERT_NO_FATAL_FAILURE(open_scene());
    const auto color = image<std::array<u16, 4>>("color", StorageFormat::RGBA16F, {{}}, wide, high);
    context.motion_vectors =
        image<std::array<u16, 2>>("forward_motion", StorageFormat::RG16F, {{}}, wide, high);
    // Nothing lies in front of the particles.
    context.fullscreen.sampled_depth =
        image<float>("nearest_depth", StorageFormat::R32F, {0.f}, wide, high);
    context.fullscreen.scene.target =
        Rhi::PassResources::current()->create_target({{&color, 1}, {}, {}});
    ASSERT_TRUE(context.fullscreen.scene.target);
    std::vector<PointLight> lights;
    context.point_lights = &lights;
    context.sun.direction = {0, -1, 0};
    context.sun.color = glm::vec3(1);
    context.sun.intensity = 1;
    camera = Camera({0, 2, 4}, {0, 1, 0}, -90, 0);
    context.prev_view_proj =
        camera.GetProjectionMatrix(float(wide), float(high)) * camera.GetViewMatrix();
    context.prev_view_proj_valid = true;

    ParticlePass particles;
    particles.init_shader(LUMINUMBRA_SOURCE_ROOT);
    particles.init_buffers();
    ASSERT_NE(particles.add_emitter(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                        "data/common/particles/fixture_sparkle.json",
                                    {0, 0, 0}),
              ParticlePass::kInvalidEmitter);
    particles.update(1);

    Rhi::DiagnosticTargets deferred, forward;
    ASSERT_TRUE(deferred.ensure(true, extent));
    ASSERT_TRUE(forward.ensure(true, extent));
    ASSERT_TRUE(Rhi::PassResources::current()->clear(forward.image(), 0));
    DiagnosticDrawTable table;
    {
        GBufferDiagnosticCapture capture(deferred, table, &forward);
        draw_scene(); // Without it there is nothing to stand in front of.
        EXPECT_GT(particles.execute(context, camera, ParticlePass::CallerState{}), 20u);
        EXPECT_FALSE(capture.refused());
        EXPECT_FALSE(capture.attachment_failed());
    }
    std::vector<DiagnosticId> ids(std::size_t{wide} * high);
    ASSERT_TRUE(Rhi::PassResources::current()->read(
        forward.image(), 0, std::as_writable_bytes(std::span(ids))));
    const auto found = owners(ids, table, DiagnosticPass::Forward);
    ASSERT_EQ(found.size(), 1u) << table.json();
    EXPECT_GT(found.begin()->second, 10u);

    // The colors are those of an ordinary frame.
    const auto texels = [&] {
        std::vector<std::array<u16, 4>> result(ids.size());
        EXPECT_TRUE(Rhi::PassResources::current()->read(
            color, 0, std::as_writable_bytes(std::span(result))));
        return result;
    };
    const auto captured = texels();
    ASSERT_TRUE(Rhi::PassResources::current()->clear(color, 0));
    EXPECT_GT(particles.execute(context, camera, ParticlePass::CallerState{}), 20u);
    EXPECT_EQ(texels(), captured);

    EXPECT_TRUE(forward.reset());
    EXPECT_TRUE(deferred.reset());
    particles.destroy_buffers();
    particles.reset_shader();
    Rhi::PassResources::current()->release(context.fullscreen.scene.target);
    close_scene();
}
} // namespace
