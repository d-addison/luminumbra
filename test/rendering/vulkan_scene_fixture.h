#pragma once

// The scene images and the pass that starts them, on Vulkan alone.
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "rendering/rhi/PassResources.h"
#include "rendering/rhi/diligent/FullscreenDevice.h"
#include "vulkan_test_messages.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <stdexcept>

namespace VulkanTest {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
namespace Vk = Luminumbra::Rendering::Rhi::DiligentBackend;
using Texel = std::array<std::uint8_t, 4>;

class VulkanScene : public testing::Test {
protected:
    // The registry between open_scene and close_scene.
    RenderResourceRegistry& resources() {
        if (!registry)
            throw std::logic_error("the scene is not open");
        return *registry;
    }
    static constexpr unsigned wide = 64, high = 32;

    void SetUp() override {
        auto made = validated();
        device = std::move(made.device);
        ASSERT_TRUE(device) << joined(made.snapshot);
        draws = std::make_unique<Vk::FullscreenDevice>(*device);
        scope.emplace(*draws);
        registry.emplace();
        context.camera = &camera;
        context.registry = &resources();
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
    }
    void TearDown() override {
        registry.reset();
        scope.reset();
        draws.reset();
        expect_clean(device);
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
        const auto handle = resources().create_texture(name, desc);
        EXPECT_TRUE(handle) << name;
        for (std::size_t layer = 0; layer < layers.size(); ++layer) {
            const std::vector<T> texels(std::size_t{width} * height, layers[layer]);
            EXPECT_TRUE(Rhi::PassResources::current()->write(
                handle, 0, static_cast<u32>(layer), std::as_bytes(std::span(texels))))
                << name;
        }
        return handle;
    }

    void open_scene() {
        camera.Zoom = 90;
        camera.Front = {0, 0, -1};
        camera.Position = {0, 0, 0};
        context.frustum_planes = planes.data();
        context.isolation = &isolation;
        context.material_lut =
            image<Texel>("material_lut", Rhi::StorageFormat::RGBA8Unorm, {{}}, 1, 4);
        context.terrain_textures = context.terrain_normals = image<Texel>(
            "terrain", Rhi::StorageFormat::RGBA8Unorm, {{61, 177, 99, 255}, {128, 128, 255, 255}});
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

        pass.init_geometry_shader(input.root_path);
        pass.init_instanced_static_mesh(input.root_path);
        pass.init_skinned_mesh(input.root_path);
        pass.init_gbuffer(resources(), wide, high);
        ASSERT_TRUE(pass.gbuffer().target);
        context.gbuffer_fbo = pass.gbuffer().target;
        context.gbuffer_position = pass.gbuffer().position();
        context.fullscreen.sampled_depth = pass.gbuffer().depth();
    }
    // The background, then every entity.
    void draw_scene() {
        ++context.frame_index;
        const auto stats = pass.execute(context, entities, input, {.cull_enabled = 1});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
    }
    void close_scene() {
        entities.clear();
        pass.reset_shaders();
        pass.destroy_skinned_mesh();
        pass.destroy_instanced_static_mesh();
        pass.destroy_gbuffer(resources());
    }

    std::unique_ptr<Vk::DeviceVk> device;
    std::unique_ptr<Vk::FullscreenDevice> draws;
    std::optional<Rhi::DeviceScope> scope;
    std::optional<RenderResourceRegistry> registry;
    Camera camera;
    RenderContext context;
    entt::registry entities;
    Client::ScenarioHarness::IsolationConfig isolation;
    std::array<glm::vec4, 6> planes{};
    GBufferPassInput input;
    GBufferPass pass;
};
} // namespace VulkanTest
