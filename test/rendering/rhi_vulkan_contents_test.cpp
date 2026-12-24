#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/rhi/DrawResources.h"
#include "luminumbra_client/rendering/rhi/PassResources.h"
#include "luminumbra_client/rendering/rhi/SceneStorage.h"
#include "rendering/PassShaderLayouts.h"
#include "rhi_vulkan_pass_fixture.h"

#include <glm/gtc/packing.hpp>

#include <cstring>

// What passes put into storage of their own while Vulkan is in use: texels, cleared masks
// and the small meshes that never change.
namespace VulkanTest {
namespace {
class RhiVulkanContents : public RhiVulkanPass {
protected:
    // Values that 16-bit floats hold exactly.
    static std::vector<float> ramp(std::size_t count) {
        std::vector<float> result(count);
        for (std::size_t i = 0; i < count; ++i)
            result[i] = static_cast<float>(i) * 0.25F - 2.0F;
        return result;
    }

    std::vector<float> halves(Rhi::TextureHandle handle, std::uint32_t texel_bytes) {
        auto* texture = draws->texture(handle);
        EXPECT_TRUE(texture);
        if (!texture)
            return {};
        const auto raw = vulkan->read(*texture, texel_bytes);
        std::vector<float> result(raw.size() / 2);
        for (std::size_t i = 0; i < result.size(); ++i) {
            glm::uint16 half = 0;
            std::memcpy(&half, &raw[i * 2], sizeof(half));
            result[i] = glm::unpackHalf1x16(half);
        }
        return result;
    }

    static std::vector<float> with_alpha(const std::vector<float>& rgb) {
        std::vector<float> result;
        for (std::size_t i = 0; i < rgb.size(); ++i) {
            result.push_back(rgb[i]);
            if (i % 3 == 2)
                result.push_back(1.0F);
        }
        return result;
    }
};

TEST_F(RhiVulkanContents, KeepsTheTexelsOfImagesAndVolumes) {
    using Rhi::ColorFormat;
    using Rhi::ColorUse;
    using Rhi::Sampling;
    RenderResourceRegistry own;
    const Rhi::DeviceScope scope(*draws);

    const auto flat = Rhi::create_color(
        own, "flat", {4, 3}, ColorFormat::RGB16, Sampling::LinearClamp, "flat", ColorUse::Sampled);
    ASSERT_TRUE(flat) << draws->last_refusal();
    const auto rgb = ramp(4 * 3 * 3);
    ASSERT_TRUE(Rhi::upload_color(own, "flat", flat, rgb));
    EXPECT_EQ(halves(flat, 8), with_alpha(rgb));
    EXPECT_FALSE(Rhi::upload_color(own, "flat", flat, std::span(rgb).first(rgb.size() - 3)));
    EXPECT_FALSE(Rhi::upload_color(own, "other", flat, rgb)) << "not the image of that name";

    const auto volume = Rhi::create_color(own,
                                          "volume",
                                          {4, 3},
                                          ColorFormat::RGB16,
                                          Sampling::LinearClamp,
                                          "volume",
                                          ColorUse::Sampled,
                                          2);
    ASSERT_TRUE(volume) << draws->last_refusal();
    const auto deep = ramp(4 * 3 * 2 * 3);
    ASSERT_TRUE(Rhi::upload_color(own, "volume", volume, deep));
    EXPECT_EQ(halves(volume, 8), with_alpha(deep));

    const auto pair = Rhi::create_color(
        own, "pair", {4, 3}, ColorFormat::RG16, Sampling::LinearClamp, "pair", ColorUse::Sampled);
    ASSERT_TRUE(pair) << draws->last_refusal();
    const auto values = ramp(4 * 3 * 2);
    std::vector<std::uint16_t> packed(values.size());
    std::ranges::transform(values, packed.begin(), glm::packHalf1x16);
    ASSERT_TRUE(Rhi::upload_half_color(own, "pair", pair, packed));
    EXPECT_EQ(halves(pair, 4), values);
}

TEST_F(RhiVulkanContents, ClearsTheTransparencyMasks) {
    RenderResourceRegistry own;
    const Rhi::DeviceScope scope(*draws);
    const auto first = Rhi::prepare_transparency_masks(own, {width, height}, false);
    ASSERT_TRUE(first) << draws->last_refusal();
    const std::vector<std::byte> full(width * height, std::byte{0xff});
    for (const auto handle : {first.reactive, first.composition}) {
        ASSERT_TRUE(draws->images().upload(handle, full));
        ASSERT_EQ(vulkan->read(*draws->texture(handle), 1), full);
    }
    const auto again = Rhi::prepare_transparency_masks(own, {width, height}, true);
    ASSERT_TRUE(again);
    EXPECT_TRUE(again.reactive == first.reactive) << "the size did not change";
    const std::vector<std::byte> empty(width * height);
    for (const auto handle : {again.reactive, again.composition})
        EXPECT_EQ(vulkan->read(*draws->texture(handle), 1), empty);
}

TEST_F(RhiVulkanContents, DrawsWithTheScreenQuadOfThePasses) {
    const std::string root = LUMINUMBRA_SOURCE_ROOT;
    Shader shader((root + "/res/shaders/ssao.vert").c_str(),
                  (root + "/res/shaders/ssao_blur.frag").c_str());
    ASSERT_TRUE(shader.IsValid());
    const auto* layout = Luminumbra::Rendering::FindPassExpectedLayout("ssao_blur");
    ASSERT_TRUE(layout && shader.ValidateLayout(*layout));
    ASSERT_NO_FATAL_FAILURE(add(shader));
    auto picture = pattern(7); // The shader reads red alone.
    for (std::size_t i = 0; i < bytes; i += 4)
        std::swap(picture[i], picture[i + 1]);
    const Rhi::SampledTexture inputs[] = {
        {"u_ssaoInput", image("picture", picture, Vk::Filter::Nearest, Vk::Wrap::Repeat)}};
    const auto target_handle = output("screen");
    RenderResourceRegistry own;
    Rhi::SceneStorage scene(own);
    Rhi::GeometryHandle screen;
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_TRUE(scene.init_screen_quad()) << draws->last_refusal();
        screen = scene.screen();
        ASSERT_TRUE(own.valid(screen)) << "passes refuse a mesh that the registry does not know";
        EXPECT_TRUE(own.valid(scene.glass()));
        EXPECT_FALSE(registry.valid(screen)) << "another registry";
        EXPECT_EQ(Resources::name(own, screen), 0u) << "OpenGL has it too";
    }
    const auto draw = [&](Rhi::CommandEncoder& device, Rhi::GeometryHandle mesh) {
        return device.draw_fullscreen({.program = shader.handle(),
                                       .resources = registry,
                                       .target = target_handle,
                                       .width = width,
                                       .height = height,
                                       .geometry = mesh,
                                       .state = Rhi::ClearColor{.set_viewport = true},
                                       .binding_exit = Rhi::BindingExit::Unbind,
                                       .textures = inputs});
    };
    ASSERT_TRUE(draw(Rhi::current_device().graphics(), quad));
    ASSERT_TRUE(draw(draws->graphics(), screen)) << draws->last_refusal();
    const auto expected = gl_pixels();
    expect_vertical_detail(expected, "screen");
    expect_near(vulkan_pixels(*drawn), expected, 1, "screen");

    scene.destroy();
    EXPECT_FALSE(own.valid(screen));
    EXPECT_FALSE(draw(draws->graphics(), screen));
}

TEST_F(RhiVulkanContents, ReleasesMeshesTargetsAndAttachments) {
    std::array<float, 108> cube{};
    cube[0] = cube[4] = 1.0F;
    RenderResourceRegistry own;
    const Rhi::DeviceScope scope(*draws);
    auto dome = Rhi::create_dome(own, cube);
    const auto dome_handle = dome.geometry;
    ASSERT_TRUE(own.valid(dome_handle)) << draws->last_refusal();
    Rhi::destroy_dome(own, dome);
    EXPECT_FALSE(dome.geometry);
    EXPECT_FALSE(own.valid(dome_handle));

    auto open = Rhi::create_dynamic_target(own, "open");
    const auto open_handle = open;
    ASSERT_TRUE(draws->images().find(open_handle));
    Rhi::destroy_dynamic_target(own, open);
    EXPECT_FALSE(draws->images().find(open_handle));

    auto attachment = Rhi::create_attachment(own, {width, height});
    const auto attachment_handle = attachment;
    ASSERT_TRUE(draws->texture(attachment_handle));
    Rhi::destroy_attachment(own, attachment);
    EXPECT_FALSE(draws->texture(attachment_handle));

    // Whatever is left goes when the registry does.
    const auto left = Rhi::create_dome(own, cube).geometry;
    ASSERT_TRUE(own.valid(left));
    own.reset();
    EXPECT_FALSE(own.valid(left));
    EXPECT_FALSE(Rhi::PassResources::owner(left));
}
} // namespace
} // namespace VulkanTest
