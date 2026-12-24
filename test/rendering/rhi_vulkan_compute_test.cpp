#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/passes/FroxelPass.h"
#include "luminumbra_client/rendering/passes/HizPyramidPass.h"
#include "luminumbra_client/rendering/passes/InstanceCullPass.h"
#include "luminumbra_client/rendering/passes/LuminanceMeterPass.h"

// Whole production compute passes, each dispatch compared on both devices.
namespace VulkanTest {
namespace {
constexpr const char* kRoot = LUMINUMBRA_SOURCE_ROOT;

GLuint filled_image(GLenum format, int w, int h, GLenum layout, const std::vector<float>& values) {
    GLuint name = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &name);
    glTextureStorage2D(name, 1, format, w, h);
    glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTextureSubImage2D(name, 0, 0, 0, w, h, layout, GL_FLOAT, values.data());
    return name;
}

// No two neighbours are alike, so a texel read from the wrong place shows.
std::vector<float> scattered(std::size_t count, float low, float high) {
    std::vector<float> values(count);
    for (std::size_t i = 0; i < count; ++i)
        values[i] = low + (high - low) * static_cast<float>(i * 7919 % 1009) / 1009.f;
    return values;
}

struct Meter {
    LuminanceMeterPass pass;
    ~Meter() {
        pass.destroy();
    }
};
struct Pyramid {
    HizPyramidPass pass;
    ~Pyramid() {
        pass.destroy();
    }
};
struct Froxels {
    FroxelPass pass;
    ~Froxels() {
        pass.destroy();
    }
};
} // namespace

TEST_F(VulkanLockstep, LuminanceMatches) {
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.luminance_reduce", "luminance_reduce.comp"));
    constexpr int w = 37, h = 19;
    const auto scene = filled_image(GL_RGBA16F, w, h, GL_RGBA, scattered(w * h * 4, .01f, 6));
    names.push_back(scene);
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.fullscreen.scene.color = Resources::import_texture(registry, "lighting_color", scene);
    Meter meter;
    buffer_tolerance = 1e-4f; // Sums of logarithms.
    lockstep([&] { EXPECT_TRUE(meter.pass.execute(ctx, kRoot)); });
}

// Each level is sampled from the one before it in the same image.
TEST_F(VulkanLockstep, DepthPyramidMatchesAtEveryLevel) {
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.hiz_pyramid", "hiz_pyramid.comp"));
    constexpr std::array<std::array<int, 2>, 4> sizes{{{32, 16}, {31, 17}, {1, 9}, {5, 1}}};
    for (const auto [w, h] : sizes) {
        SCOPED_TRACE(std::to_string(w) + "x" + std::to_string(h));
        const auto key = "depth" + std::to_string(w);
        const auto depth = filled_image(
            GL_DEPTH_COMPONENT32F, w, h, GL_DEPTH_COMPONENT, scattered(std::size_t(w * h), 0, 1));
        names.push_back(depth);
        Pyramid pyramid;
        pyramid.pass.set_enabled(true);
        const HizPyramidPass::Input input{Resources::import_texture(registry, key.c_str(), depth),
                                          static_cast<std::uint32_t>(w),
                                          static_cast<std::uint32_t>(h),
                                          &registry};
        const auto before = compared();
        lockstep(
            [&] { EXPECT_EQ(pyramid.pass.execute(input, kRoot), HizPyramidPass::Status::Built); });
        EXPECT_EQ(compared() - before, pyramid.pass.level_count());
    }
}

TEST_F(VulkanLockstep, FroxelsMatch) {
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.froxel_inject", "froxel_inject.comp"));
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.froxel_integrate", "froxel_integrate.comp"));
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
    Froxels froxels;
    image_tolerance = .002f;
    const auto before = compared();
    lockstep([&] {
        EXPECT_TRUE(froxels.pass.execute_inject(ctx, kRoot));
        froxels.pass.execute_integrate(ctx);
    });
    EXPECT_EQ(compared() - before, 2u);
}

TEST_F(VulkanLockstep, InstanceCullingMatches) {
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.hiz_pyramid", "hiz_pyramid.comp"));
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.instance_cull", "instance_cull.comp"));
    constexpr int w = 17, h = 9;
    constexpr auto distances = std::to_array<float>({9, 10, 11, 12, 20, 40, 80, 160, 320});
    constexpr auto n = distances.size();
    // Instances of one bin land in any order.
    arrange[{"shader.instance_cull", 5u}] = [](std::vector<std::byte>& bytes) {
        std::vector<Rhi::IndexedRange> commands(bytes.size() / sizeof(Rhi::IndexedRange));
        std::memcpy(commands.data(), bytes.data(), commands.size() * sizeof(commands[0]));
        for (std::size_t bin = 0; (bin + 1) * n <= commands.size(); ++bin)
            std::ranges::sort(std::span(commands).subspan(bin * n, n), {}, [](const auto& command) {
                return std::pair(command.count == 0, command.base_instance);
            });
        std::memcpy(bytes.data(), commands.data(), commands.size() * sizeof(commands[0]));
    };
    const auto depth = filled_image(
        GL_DEPTH_COMPONENT32F, w, h, GL_DEPTH_COMPONENT, std::vector<float>(w * h, .6f));
    names.push_back(depth);
    const HizPyramidPass::Input input{
        Resources::import_texture(registry, "cull_depth", depth), w, h, &registry};
    CullView view;
    view.planes[0] = {-1, 0, 0, 60};
    view.current[0][0] = view.current[1][1] = .01f;
    view.current[2][2] = .001f;
    view.current[3][2] = .5f;
    view.focal = 100;
    std::array<CullInstance, n> items{};
    std::array<int, n> history{-1, -1, 0, 0, 2, 1, 3, 4, -1};
    for (std::size_t i = 0; i < n; ++i) {
        items[i].slot = static_cast<Luminumbra::u32>(i);
        items[i].model[3].z = distances[i];
    }
    items[6].model[3].x = 80;
    items[7].scale = 2;
    CullGroup group;
    group.radius = 1;
    std::array<CullBin, kStaticPropLodCount> bins{};
    for (Luminumbra::u32 i = 0; i < bins.size(); ++i) {
        group.levels[i] = {{0, 0, 0, 1}, .2f * static_cast<float>(i), 0, 30 - 3 * i, i};
        bins[i] = {static_cast<Luminumbra::u32>(i * n), n};
    }
    InstanceCullPass pass;
    lockstep([&] {
        pass.terrain(view, input, kRoot, 1);
        pass.terrain(view, input, kRoot, 2);
        ASSERT_EQ(view.use_hiz, 1u);
        // Seeded, then from the history the first dispatch wrote.
        for (const bool seed : {true, false})
            ASSERT_TRUE(pass.dispatch(kRoot,
                                      view,
                                      items,
                                      std::span(&group, 1),
                                      bins,
                                      seed ? std::span<const int>(history) : std::span<const int>{},
                                      pass.prior_depth(),
                                      pass.current_depth()));
    });
}

// A command OpenGL refuses must be refused on Vulkan, and write nothing.
TEST_F(VulkanLockstep, BadDispatchesAreRefusedAlike) {
    constexpr const char* source = R"(#version 450 core
layout(local_size_x = 1) in;
layout(std430, binding = 0) buffer Values { float values[]; };
uniform float u_scale;
void main() { values[gl_GlobalInvocationID.x] = u_scale * float(gl_GlobalInvocationID.x + 1u); }
)";
    const auto program = create_compute_program(source);
    ASSERT_TRUE(program);
    glObjectLabel(GL_PROGRAM, Rhi::Gl::program_name(program.handle()), -1, "test.scale");
    ASSERT_TRUE(Rhi::prepare_compute(program.handle(),
                                     {.name = "scale",
                                      .buffers = {{0, Rhi::Access::ReadWrite, 4 * sizeof(float)}},
                                      .constants = {{"u_scale", Rhi::ValueType::Float}}}));
    compute_text("test.scale", source);
    Rhi::StorageBuffer buffer;
    ASSERT_TRUE(buffer.allocate(4 * sizeof(float), "test.values"));
    const std::array<Rhi::ComputeValue, 1> scale{2.5f}, wrong{3};
    const std::array<Rhi::BufferView, 1> bound{{{buffer.handle(), Rhi::NextUse::CopySource}}};
    const Rhi::ComputeDispatch command{
        .program = program.handle(), .x = 4, .buffers = bound, .constants = scale};
    const auto run = [&](const Rhi::ComputeDispatch& given) {
        lockstep(
            [&] { EXPECT_EQ(Rhi::current_device().graphics().dispatch(given), expect_accepted); });
    };
    run(command);
    expect_accepted = false;
    auto bad = command;
    bad.x = 0;
    run(bad);
    bad = command;
    bad.constants = wrong;
    run(bad);
    bad = command;
    bad.buffers = {};
    run(bad);
    expect_accepted = true;
    run(command);
}
} // namespace VulkanTest
