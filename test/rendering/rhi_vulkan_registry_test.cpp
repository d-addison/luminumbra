#include "luminumbra_client/rendering/PassShaderLayouts.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "rhi_vulkan_pass_fixture.h"

#include <filesystem>
#include <fstream>

// Textures, depth buffers and targets that the registry allocates while Vulkan is in use.
namespace VulkanTest {
namespace {
using Extent = RenderResourceRegistry::TargetExtent;
constexpr auto kDepth = Rhi::ResourceKind::DepthAttachment;

constexpr const char* kVertex = R"(#version 450 core
layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec2 v_uv;
void main() {
    v_uv = uv;
    gl_Position = vec4(position, 1.0);
}
)";
constexpr const char* kFragment = R"(#version 450 core
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 color;
layout(location = 1) out vec4 place;
layout(binding = 0) uniform sampler2D u_image;
void main() {
    color = texture(u_image, v_uv);
    place = vec4(v_uv, 0.25, 1.0);
}
)";

TextureDesc color_desc(unsigned across, unsigned down) {
    TextureDesc desc;
    desc.width = across;
    desc.height = down;
    desc.format = Rhi::StorageFormat::RGBA8Unorm;
    desc.min_filter = desc.mag_filter = Rhi::SamplerFilter::Linear;
    desc.wrap_s = desc.wrap_t = Rhi::SamplerWrap::ClampToEdge;
    return desc;
}

class RhiVulkanRegistry : public RhiVulkanPass {
protected:
    static Rhi::TargetHandle allocate(RenderResourceRegistry& to, unsigned across, unsigned down) {
        EXPECT_TRUE(to.create_texture("color", color_desc(across, down)));
        EXPECT_TRUE(to.create_texture("place", color_desc(across, down)));
        RenderbufferDesc depth;
        depth.width = across;
        depth.height = down;
        depth.format = Rhi::StorageFormat::Depth24;
        EXPECT_TRUE(to.create_renderbuffer("depth", depth));
        FboDesc target_desc;
        // The order of the attachments must not decide the order of the outputs.
        target_desc.attachments = {{Rhi::AttachmentAspect::Color1, "place"},
                                   {Rhi::AttachmentAspect::Color0, "color"},
                                   {Rhi::AttachmentAspect::Depth, "depth", kDepth}};
        target_desc.draw_buffers = {Rhi::AttachmentAspect::Color0, Rhi::AttachmentAspect::Color1};
        return to.create_fbo("both", target_desc);
    }

    static Pixels gl_image(const RenderResourceRegistry& from, const char* name) {
        Pixels result{};
        ComputeTest::ReadTexture(Resources::texture_name(from, name),
                                 0,
                                 GL_RGBA,
                                 GL_UNSIGNED_BYTE,
                                 result.data(),
                                 sizeof(result));
        return result;
    }

    // Built on the device in use.
    static std::unique_ptr<Shader> shader() {
        const auto folder =
            std::filesystem::path(testing::TempDir()) / "lumin_vulkan_registry_shader";
        std::filesystem::create_directories(folder);
        const auto vertex = (folder / "both.vert").string();
        const auto fragment = (folder / "both.frag").string();
        std::ofstream(vertex, std::ios::trunc) << kVertex;
        std::ofstream(fragment, std::ios::trunc) << kFragment;
        auto made = std::make_unique<Shader>(vertex.c_str(), fragment.c_str());
        EXPECT_TRUE(made->IsValid()) << made->Diagnostic();
        ExpectedLayout layout;
        layout.pass_name = "both";
        layout.samplers = {{"u_image", SamplerType::Sampler2D, 0}};
        EXPECT_TRUE(made->ValidateLayout(layout));
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
        return made;
    }
};

TEST_F(RhiVulkanRegistry, TargetsDrawLikeOpenGlBeforeAndAfterAResize) {
    const Rhi::SampledTexture inputs[] = {{"u_image", image("picture", pattern(5))}};
    const auto draw = [&](const Shader& with, const RenderResourceRegistry& from) {
        return Rhi::current_device().graphics().draw_fullscreen(
            {.program = with.handle(),
             .resources = from,
             .target = from.fbo("both"),
             .width = width,
             .height = height,
             .geometry = quad,
             .state = Rhi::ClearColor{.set_viewport = true},
             .binding_exit = Rhi::BindingExit::Unbind,
             .textures = inputs});
    };
    // OpenGL needs the target, the image and the quad in one registry.
    auto& on_gl = registry;
    RenderResourceRegistry on_vulkan;
    const auto gl_shader = shader();
    ASSERT_TRUE(allocate(on_gl, width, height));
    ASSERT_TRUE(draw(*gl_shader, on_gl));
    // Read before Vulkan is in use, because the reader works on the device in use.
    const std::array pictures{std::pair{"color", gl_image(on_gl, "color")},
                              std::pair{"place", gl_image(on_gl, "place")}};

    const Rhi::DeviceScope scope(*draws);
    const auto vulkan_shader = shader();
    const auto compare = [&] {
        ASSERT_TRUE(draw(*vulkan_shader, on_vulkan)) << draws->last_refusal();
        for (const auto& [name, expected] : pictures) {
            expect_vertical_detail(expected, name);
            EXPECT_EQ(Resources::texture_name(on_vulkan, name), 0u) << "OpenGL has it too";
            auto* texture = draws->texture(on_vulkan.texture(name));
            ASSERT_TRUE(texture) << name;
            expect_near(vulkan_pixels(*texture), expected, 1, name);
        }
    };
    ASSERT_TRUE(allocate(on_vulkan, width, height)) << draws->last_refusal();
    ASSERT_NO_FATAL_FAILURE(compare());
    EXPECT_FALSE(draws->graphics().draw_fullscreen({.program = vulkan_shader->handle(),
                                                    .resources = on_vulkan,
                                                    .target = on_vulkan.fbo("both"),
                                                    .width = width,
                                                    .height = height,
                                                    .geometry = quad,
                                                    .state = Rhi::Blend::Additive,
                                                    .binding_exit = Rhi::BindingExit::Unbind,
                                                    .textures = inputs}))
        << "only the first image would be drawn";

    const auto old_color = on_vulkan.texture("color");
    const auto old_depth = on_vulkan.renderbuffer("depth");
    const auto old_target = on_vulkan.fbo("both");
    const Extent small[] = {{"color", 4, 2}, {"place", 4, 2}, {"depth", 4, 2, kDepth}};
    const Extent back[] = {
        {"color", width, height}, {"place", width, height}, {"depth", width, height, kDepth}};
    EXPECT_FALSE(on_vulkan.resize_texture("color", 4, 2)) << "one image of a group";
    ASSERT_TRUE(on_vulkan.replace_targets(small));
    EXPECT_EQ(draws->texture(on_vulkan.texture("color"))->GetDesc().Width, 4u);
    ASSERT_TRUE(on_vulkan.replace_targets(back));
    EXPECT_FALSE(on_vulkan.valid(old_color));
    EXPECT_FALSE(on_vulkan.valid(old_depth));
    EXPECT_FALSE(on_vulkan.valid(old_target));
    EXPECT_FALSE(draws->texture(old_color));
    EXPECT_FALSE(draws->images().find(old_depth));
    EXPECT_FALSE(draws->images().find(old_target));
    ASSERT_NO_FATAL_FAILURE(compare());
}

TEST_F(RhiVulkanRegistry, ResizesOneImageAndMakesArraysAndVolumes) {
    RenderResourceRegistry own;
    const Rhi::DeviceScope scope(*draws);
    const auto before = own.create_texture("alone", color_desc(4, 4));
    ASSERT_TRUE(before);
    FboDesc desc;
    desc.attachments = {{Rhi::AttachmentAspect::Color0, "alone"}};
    const auto target_before = own.create_fbo("target", desc);
    ASSERT_TRUE(target_before);
    ASSERT_TRUE(own.resize_texture("alone", 8, 6));
    EXPECT_FALSE(own.valid(before));
    EXPECT_FALSE(own.valid(target_before));
    const auto* target_now = draws->images().find(own.fbo("target"));
    ASSERT_TRUE(target_now);
    EXPECT_EQ(target_now->color.RawPtr(), draws->texture(own.texture("alone")));
    EXPECT_EQ(target_now->color->GetDesc().Height, 6u);
    EXPECT_EQ(own.allocated_bytes(), 8u * 6u * 4u);

    auto layered = color_desc(4, 4);
    layered.layers = 3;
    ASSERT_TRUE(own.create_texture("layers", layered));
    const auto& array = draws->texture(own.texture("layers"))->GetDesc();
    EXPECT_EQ(array.Type, Diligent::RESOURCE_DIM_TEX_2D_ARRAY);
    EXPECT_EQ(array.ArraySize, 3u);
    auto deep = color_desc(4, 4);
    deep.depth = 5;
    ASSERT_TRUE(own.create_texture("volume", deep));
    const auto& volume = draws->texture(own.texture("volume"))->GetDesc();
    EXPECT_EQ(volume.Type, Diligent::RESOURCE_DIM_TEX_3D);
    EXPECT_EQ(volume.Depth, 5u);
}

TEST_F(RhiVulkanRegistry, KeepsTheDevicesApartAndReleasesWhatItOwns) {
    RenderResourceRegistry on_gl, own;
    ASSERT_TRUE(allocate(on_gl, 4, 4));
    const Extent larger[] = {{"color", 8, 8}, {"place", 8, 8}, {"depth", 8, 8, kDepth}};
    Rhi::TextureHandle color;
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_TRUE(allocate(own, 4, 4));
        color = own.texture("color");
        EXPECT_FALSE(own.create_texture("color", color_desc(4, 4))) << "the name is taken";
        EXPECT_FALSE(on_gl.replace_targets(larger)) << "OpenGL storage while Vulkan is in use";
        EXPECT_FALSE(on_gl.valid(color));
        EXPECT_FALSE(on_gl.release(color));
    }
    EXPECT_FALSE(own.replace_targets(larger)) << "Vulkan storage while OpenGL is in use";
    EXPECT_TRUE(own.valid(color));

    // The scope is over, but the storage still goes back to the device that made it.
    const auto both = own.fbo("both");
    own.destroy_owned("color");
    EXPECT_FALSE(own.owns_fbo("both")) << "it drew into the image that is gone";
    EXPECT_FALSE(draws->texture(color));
    EXPECT_FALSE(draws->images().find(both));
    const auto place = own.texture("place");
    EXPECT_TRUE(own.release(place));
    EXPECT_FALSE(own.release(place));
    EXPECT_FALSE(draws->texture(place));
}

TEST_F(RhiVulkanRegistry, OutlivesTheDevice) {
    RenderResourceRegistry own;
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_TRUE(allocate(own, 4, 4));
    }
    const auto color = own.texture("color");
    draws.reset();
    EXPECT_FALSE(own.valid(color));
    own.destroy_all_owned();
    EXPECT_FALSE(own.owns_texture("color"));
}

TEST_F(RhiVulkanRegistry, KeepsJointMatricesWithinTheirStorage) {
    RenderResourceRegistry own;
    const Rhi::DeviceScope scope(*draws);
    ASSERT_TRUE(own.reserve_palette_history(2));
    EXPECT_TRUE(own.reserve_palette_history(2));
    EXPECT_FALSE(own.reserve_palette_history(3)) << "the size is fixed";
    const auto joint = std::to_array<float>({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
    own.begin_motion();
    EXPECT_TRUE(own.store_palette(1, joint));

    auto& device = *Rhi::PassResources::current();
    const auto all = own.allocated_bytes();
    ASSERT_GT(all, sizeof(joint));
    const auto data = std::as_bytes(std::span(joint));
    EXPECT_TRUE(device.write_palette_history(all - sizeof(joint), data));
    EXPECT_FALSE(device.write_palette_history(all - sizeof(joint) + 4, data));
    own.destroy_all_owned();
    EXPECT_FALSE(own.store_palette(1, joint));
    EXPECT_FALSE(device.write_palette_history(0, data));
}

TEST_F(RhiVulkanRegistry, RefusesStorageOnALostDevice) {
    RenderResourceRegistry own;
    const Rhi::DeviceScope scope(*draws);
    vulkan->finish();
    vulkan->lose("test");
    EXPECT_FALSE(own.create_texture("late", color_desc(4, 4)));
    EXPECT_FALSE(own.owns_texture("late"));
}
} // namespace
} // namespace VulkanTest
