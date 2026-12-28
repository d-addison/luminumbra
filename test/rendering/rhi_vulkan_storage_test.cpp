#include "rhi_vulkan_mirror.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/passes/FroxelPass.h"
#include "luminumbra_client/rendering/passes/HizPyramidPass.h"
#include "luminumbra_client/rendering/passes/LuminanceMeterPass.h"
#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"

#include <cstring>
#include <optional>

// Passes that keep their programs, images and buffers on Vulkan. Only the inputs, which
// other passes own, are copied from OpenGL.
namespace VulkanTest {
namespace {
constexpr const char* kRoot = LUMINUMBRA_SOURCE_ROOT;

constexpr const char* kFill = R"(#version 450 core
layout(local_size_x = 1) in;
layout(std430, binding = 2) buffer Values { uint values[]; };
uniform int u_add;
void main() { values[gl_GlobalInvocationID.x] += uint(u_add); }
)";

// A pass that is destroyed with whatever device is in use at that moment.
template<class Pass>
struct Owned {
    Pass pass;
    ~Owned() {
        pass.destroy();
    }
};

class RhiVulkanStorage : public VulkanParity {
protected:
    Rhi::TextureHandle
    input(const char* key, GLenum format, int w, int h, GLenum layout, int channels, float high) {
        std::vector<float> values(std::size_t(w * h * channels));
        for (std::size_t i = 0; i < values.size(); ++i) // No two neighbours are alike.
            values[i] = .01f + high * static_cast<float>(i * 7919 % 1009) / 1009.f;
        GLuint name = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &name);
        names.push_back(name);
        glTextureStorage2D(name, 1, format, w, h);
        glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTextureSubImage2D(name, 0, 0, 0, w, h, layout, GL_FLOAT, values.data());
        const auto handle = Resources::import_texture(registry, key, name);
        mirror(handle, key);
        return handle;
    }

    void expect_same_image(Rhi::TextureHandle actual,
                           Rhi::TextureHandle expected,
                           unsigned level,
                           float tolerance) {
        const auto name = Rhi::Gl::image_name(expected);
        const auto from = shape(name);
        ASSERT_TRUE(from.format);
        ASSERT_TRUE(draws->texture(actual));
        EXPECT_EQ(Rhi::Gl::image_name(actual), 0u) << "OpenGL has the image too";
        const auto& layout = from.format->layout;
        expect_same(channels(vulkan->read(*draws->texture(actual), layout.texel(), level), layout),
                    channels(gl_bytes(name, from, static_cast<int>(level)), layout),
                    tolerance,
                    ("level " + std::to_string(level)).c_str());
    }

    std::optional<float> metered(LuminanceMeterPass& pass) {
        const void* value = nullptr;
        std::size_t size = 0;
        if (!pass.consume(&value, &size))
            return {};
        float result = 0;
        std::memcpy(&result, value, sizeof(result));
        return result;
    }

    ComputeProgramResult fill_program() {
        return CreateCachedComputeProgram(kFill);
    }
    static Rhi::ComputeLayout fill_layout() {
        return {.name = "fill",
                .buffers = {{2, Rhi::Access::ReadWrite, 4}},
                .constants = {{"u_add", Rhi::ValueType::Int}}};
    }
    static bool add(const Rhi::Program& program, Rhi::BufferHandle values, int amount) {
        const Rhi::ComputeValue constants[]{amount};
        const Rhi::BufferView buffers[]{{values, Rhi::NextUse::Storage | Rhi::NextUse::CopySource}};
        return Rhi::current_device().graphics().dispatch(
            {.program = program.handle(), .x = 4, .buffers = buffers, .constants = constants});
    }
};

TEST_F(RhiVulkanStorage, DepthPyramidOwnsItsImagesThere) {
    const auto depth = input("depth", GL_DEPTH_COMPONENT32F, 31, 17, GL_DEPTH_COMPONENT, 1, .9f);
    const HizPyramidPass::Input scene{depth, 31, 17, &registry};
    Owned<HizPyramidPass> expected, actual;
    expected.pass.set_enabled(true);
    actual.pass.set_enabled(true);
    ASSERT_EQ(expected.pass.execute(scene, kRoot), HizPyramidPass::Status::Built);
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_EQ(actual.pass.execute(scene, kRoot), HizPyramidPass::Status::Built)
            << draws->last_refusal();
        EXPECT_TRUE(actual.pass.program_ready());
    }
    ASSERT_EQ(actual.pass.level_count(), expected.pass.level_count());
    for (unsigned level = 0; level < expected.pass.level_count(); ++level)
        expect_same_image(actual.pass.pyramid_texture(), expected.pass.pyramid_texture(), level, 0);

    // Released from outside the scope, as at shutdown.
    const auto image = actual.pass.pyramid_texture();
    actual.pass.destroy();
    EXPECT_FALSE(draws->texture(image));
    EXPECT_FALSE(actual.pass.program_ready());
}

TEST_F(RhiVulkanStorage, FroxelsPassTheirVolumeFromOneProgramToTheNext) {
    Camera camera;
    camera.Position = {3, 12, -5};
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.volumetric_quality = 1;
    ctx.camera = &camera;
    ctx.screen_width = 160;
    ctx.screen_height = 90;
    ctx.sun.direction = glm::normalize(glm::vec3(.3f, -.8f, .5f));
    ctx.sun.color = {3, 2.5f, 2};
    ctx.sky_ambient_color = {.2f, .3f, .5f};
    Owned<FroxelPass> expected, actual;
    ASSERT_TRUE(expected.pass.execute_inject(ctx, kRoot));
    expected.pass.execute_integrate(ctx);
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_TRUE(actual.pass.execute_inject(ctx, kRoot)) << draws->last_refusal();
        actual.pass.execute_integrate(ctx);
        EXPECT_EQ(draws->last_refusal(), "");
    }
    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    expect_same_image(
        actual.pass.integrated_texture(), expected.pass.integrated_texture(), 0, .002f);
}

TEST_F(RhiVulkanStorage, MeteredLightComesBackToTheProcessor) {
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.fullscreen.scene.color = input("lighting_color", GL_RGBA16F, 37, 19, GL_RGBA, 4, 6);
    Owned<LuminanceMeterPass> expected, actual;
    ASSERT_TRUE(expected.pass.execute(ctx, kRoot));
    glFinish();
    const auto wanted = metered(expected.pass);
    ASSERT_TRUE(wanted);
    const Rhi::DeviceScope scope(*draws);
    ASSERT_TRUE(actual.pass.execute(ctx, kRoot)) << draws->last_refusal();
    vulkan->finish();
    const auto measured = metered(actual.pass);
    ASSERT_TRUE(measured);
    EXPECT_NEAR(*measured, *wanted, 1e-4f * std::max(1.f, std::abs(*wanted)));
}

TEST_F(RhiVulkanStorage, BuffersKeepTheRulesOfOpenGl) {
    constexpr std::array<std::uint32_t, 4> start{1, 2, 3, 4};
    std::array<std::uint32_t, 4> seen{};
    const auto run = [&] {
        auto made = fill_program();
        ASSERT_TRUE(made.program) << made.log;
        ASSERT_TRUE(Rhi::prepare_compute(made.program.handle(), fill_layout()));
        EXPECT_FALSE(Rhi::prepare_compute(made.program.handle(), fill_layout())) << "once only";
        Rhi::StorageBuffer values;
        ASSERT_TRUE(values.allocate(
            sizeof(start), "values", Rhi::BufferUsage::ReadbackSource, start.data()));
        const auto bytes = std::as_writable_bytes(std::span(seen));
        EXPECT_FALSE(values.read_capture(bytes)) << "nothing said that it will be copied";

        const std::uint32_t five = 5;
        EXPECT_TRUE(values.update(4, 4, &five));
        EXPECT_FALSE(values.update(16, 4, &five));
        EXPECT_FALSE(values.update(0, 4, nullptr));
        ASSERT_TRUE(add(made.program, values.handle(), 10));
        ASSERT_TRUE(values.read_capture(bytes));
        EXPECT_EQ(seen, (std::array<std::uint32_t, 4>{11, 15, 13, 14}));

        values.clear();
        ASSERT_TRUE(add(made.program, values.handle(), 7));
        ASSERT_TRUE(values.read_capture(bytes));
        EXPECT_EQ(seen, (std::array<std::uint32_t, 4>{7, 7, 7, 7}));
    };
    {
        SCOPED_TRACE("OpenGL");
        run();
    }
    SCOPED_TRACE("Vulkan");
    const Rhi::DeviceScope scope(*draws);
    run();
}

TEST_F(RhiVulkanStorage, ABadProgramIsACompileFailure) {
    const Rhi::DeviceScope scope(*draws);
    const auto made = CreateCachedComputeProgram("#version 450 core\nvoid main() { no }\n");
    EXPECT_FALSE(made.program);
    EXPECT_EQ(made.failure, ComputeProgramFailure::Compile);
    EXPECT_FALSE(made.log.empty());
    bad_shaders = 1;
}

// One owner may be filled again after the backend changed. The old object must go back to
// the device that made it.
TEST_F(RhiVulkanStorage, OwnersMoveBetweenDevices) {
    Rhi::StorageBuffer values;
    Rhi::StorageImage image;
    const Rhi::ImageDesc desc{Rhi::ImageFormat::R32Float, 4, 4};
    Rhi::BufferHandle on_vulkan;
    Rhi::TextureHandle picture;
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_TRUE(values.allocate(16, "values"));
        ASSERT_TRUE(image.allocate(desc, "image"));
        on_vulkan = values.handle();
        picture = image.handle();
    }
    EXPECT_EQ(Rhi::Gl::buffer_name(on_vulkan), 0u);
    EXPECT_TRUE(draws->compute().find(on_vulkan));
    ASSERT_TRUE(values.allocate(16, "values"));
    ASSERT_TRUE(image.allocate(desc, "image"));
    EXPECT_FALSE(draws->compute().find(on_vulkan));
    EXPECT_FALSE(draws->texture(picture));
    const auto on_opengl = Rhi::Gl::buffer_name(values.handle());
    EXPECT_NE(on_opengl, 0u);
    EXPECT_NE(Rhi::Gl::image_name(image.handle()), 0u);

    const Rhi::DeviceScope scope(*draws);
    ASSERT_TRUE(values.allocate(16, "values"));
    EXPECT_FALSE(glIsBuffer(on_opengl));
    EXPECT_TRUE(draws->compute().find(values.handle()));
}

TEST_F(RhiVulkanStorage, OwnersMayOutliveTheDevice) {
    Rhi::StorageBuffer values;
    Rhi::StorageImage image;
    Rhi::Program program;
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_TRUE(values.allocate(16, "values"));
        ASSERT_TRUE(image.allocate({Rhi::ImageFormat::R32Float, 4, 4}, "image"));
        program = std::move(fill_program().program);
        ASSERT_TRUE(program);
    }
    draws.reset();
    EXPECT_FALSE(program);
    const std::uint32_t one = 1;
    EXPECT_FALSE(values.update(0, 4, &one));
    values.reset();
    image.reset();
    program.reset();
    ASSERT_TRUE(values.allocate(16, "values"));
    EXPECT_NE(Rhi::Gl::buffer_name(values.handle()), 0u);
}

TEST_F(RhiVulkanStorage, ALostDeviceTakesNothingNew) {
    const Rhi::DeviceScope scope(*draws);
    Rhi::StorageBuffer values;
    ASSERT_TRUE(values.allocate(16, "values"));
    vulkan->finish();
    vulkan->lose("test");
    const std::uint32_t one = 1;
    EXPECT_FALSE(values.update(0, 4, &one));
    EXPECT_FALSE(values.allocate(32, "more"));
    Rhi::StorageImage image;
    EXPECT_FALSE(image.allocate({Rhi::ImageFormat::R32Float, 4, 4}, "image"));
    EXPECT_FALSE(fill_program().program);
}
} // namespace
} // namespace VulkanTest
