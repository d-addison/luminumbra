// Diagnostic captures on Vulkan: which draw owns each pixel, and the images beside it.
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/DiagnosticDrawTable.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "rendering/rhi/DiagnosticTargets.h"
#include "rendering/rhi/PassResources.h"
#include "rendering/rhi/diligent/FullscreenDevice.h"
#include "vulkan_test_messages.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
namespace Vk = Luminumbra::Rendering::Rhi::DiligentBackend;
using Texel = std::array<std::uint8_t, 4>;

class RhiVulkanDiagnostic : public testing::Test {
protected:
    static constexpr unsigned wide = 64, high = 32;
    static constexpr DiagnosticExtent extent{wide, high};

    void SetUp() override {
        auto made = VulkanTest::validated();
        device = std::move(made.device);
        ASSERT_TRUE(device) << VulkanTest::joined(made.snapshot);
        draws = std::make_unique<Vk::FullscreenDevice>(*device);
        scope.emplace(*draws);
        registry.emplace();
        context.camera = &camera;
        context.registry = &*registry;
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
    }
    void TearDown() override {
        registry.reset();
        scope.reset();
        draws.reset();
        VulkanTest::expect_clean(device);
    }

    // Layers of one flat value each.
    template<class T>
    Rhi::TextureHandle image(const char* name,
                             Rhi::StorageFormat format,
                             const std::vector<T>& layers,
                             unsigned width = 1,
                             unsigned height = 1) {
        TextureDesc desc;
        desc.width = width;
        desc.height = height;
        desc.layers = static_cast<u32>(layers.size());
        desc.format = format;
        desc.min_filter = desc.mag_filter = Rhi::SamplerFilter::Nearest;
        const auto handle = registry->create_texture(name, desc);
        EXPECT_TRUE(handle) << name;
        for (std::size_t layer = 0; layer < layers.size(); ++layer) {
            const std::vector<T> texels(std::size_t{width} * height, layers[layer]);
            EXPECT_TRUE(Rhi::PassResources::current()->write(
                handle, 0, static_cast<u32>(layer), std::as_bytes(std::span(texels))))
                << name;
        }
        return handle;
    }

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

    std::unique_ptr<Vk::DeviceVk> device;
    std::unique_ptr<Vk::FullscreenDevice> draws;
    std::optional<Rhi::DeviceScope> scope;
    std::optional<RenderResourceRegistry> registry;
    Camera camera;
    RenderContext context;
};

TEST_F(RhiVulkanDiagnostic, NamesTheOwnerOfEachScenePixel) {
    entt::registry entities;
    Client::ScenarioHarness::IsolationConfig isolation;
    std::array<glm::vec4, 6> planes{};
    camera.Zoom = 90;
    camera.Front = {0, 0, -1};
    camera.Position = {0, 0, 0};
    context.frustum_planes = planes.data();
    context.isolation = &isolation;
    context.material_lut = image<Texel>("material_lut", Rhi::StorageFormat::RGBA8Unorm, {{}}, 1, 4);
    context.terrain_textures = context.terrain_normals = image<Texel>(
        "terrain", Rhi::StorageFormat::RGBA8Unorm, {{61, 177, 99, 255}, {128, 128, 255, 255}});
    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.submit_ladder = [](const FarWorldPrepareDraw&) {
        return FarWorldSubmitStats{};
    };
    input.far_selection =
        SelectFarWorld(FarWorldMode::Legacy, FarWorldPurpose::World, FarWorldRefusal::None);
    camera.SelectFarWorldPlane(FarWorldMode::Legacy);
    const auto projection = camera.GetProjectionMatrix(float(wide), float(high));
    context.prev_view_proj = projection;
    context.set_gbuffer_depth_contract(false, projection, context.taau_jitter_ndc);

    GBufferPass pass;
    pass.init_geometry_shader(input.root_path);
    pass.init_instanced_static_mesh(input.root_path);
    pass.init_skinned_mesh(input.root_path);
    pass.init_gbuffer(*registry, wide, high);
    ASSERT_TRUE(pass.gbuffer().target);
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
        ++context.frame_index;
        {
            GBufferDiagnosticCapture capture(targets, table);
            const auto stats = pass.execute(context, entities, input, {.cull_enabled = 1});
            EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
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
    ++context.frame_index;
    (void)pass.execute(context, entities, input, {.cull_enabled = 1});
    ASSERT_TRUE(source.read_ids(after));
    EXPECT_EQ(before, after);

    EXPECT_TRUE(targets.reset());
    EXPECT_FALSE(source.read_ids(after)) << "there is no plane any more";
    pass.reset_shaders();
    pass.destroy_skinned_mesh();
    pass.destroy_instanced_static_mesh();
    pass.destroy_gbuffer(*registry);
}

// Particles write two images. The identities go to the seventh output, so the ones between
// stay empty.
TEST_F(RhiVulkanDiagnostic, NamesTheParticlesInFrontOfTheScene) {
    using Rhi::StorageFormat;
    const auto color = image<std::array<u16, 4>>("color", StorageFormat::RGBA16F, {{}}, wide, high);
    context.motion_vectors =
        image<std::array<u16, 2>>("motion_vectors", StorageFormat::RG16F, {{}}, wide, high);
    // Nothing lies in front of the particles.
    context.fullscreen.sampled_depth =
        image<float>("gbuffer_depth", StorageFormat::R32F, {0.f}, wide, high);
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

    ParticlePass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    ASSERT_NE(pass.add_emitter(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                   "data/common/particles/fixture_sparkle.json",
                               {0, 0, 0}),
              ParticlePass::kInvalidEmitter);
    pass.update(1);

    Rhi::DiagnosticTargets deferred, forward;
    ASSERT_TRUE(deferred.ensure(true, extent));
    ASSERT_TRUE(forward.ensure(true, extent));
    ASSERT_TRUE(Rhi::PassResources::current()->clear(forward.image(), 0));
    DiagnosticDrawTable table;
    {
        GBufferDiagnosticCapture capture(deferred, table, &forward);
        EXPECT_GT(pass.execute(context, camera, ParticlePass::CallerState{}), 20u);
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
    EXPECT_GT(pass.execute(context, camera, ParticlePass::CallerState{}), 20u);
    EXPECT_EQ(texels(), captured);

    EXPECT_TRUE(forward.reset());
    EXPECT_TRUE(deferred.reset());
    pass.destroy_buffers();
    pass.reset_shader();
    Rhi::PassResources::current()->release(context.fullscreen.scene.target);
}
} // namespace
