#include "compute_readback.h"
#include "foliage_rebuild_fixture.h"
#include "rendering/Camera.h"
#include "rendering/FroxelGrid.h"
#include "rendering/Shader.h"
#include "rendering/passes/FroxelPass.h"
#include "rendering/passes/LuminanceMeterPass.h"
#include "rendering/rhi/GraphicsDevice.h"
#include "rendering/rhi/gl/Compute.h"
#include "rendering/rhi/gl/Resources.h"

#include <cmath>
#include <glm/gtc/packing.hpp>

namespace {
using namespace Luminumbra::Rendering;
using namespace ComputeTest;
class RhiCompute : public FoliageTest::FoliageRebuildTest {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(FoliageRebuildTest::SetUp());
        RecordProperty("renderer", reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    }
    void TearDown() override {
        GLint program = -1;
        if (glfwGetCurrentContext() && glad_glGetIntegerv) {
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            EXPECT_EQ(program, 0);
        }
        FoliageRebuildTest::TearDown();
    }
};

TEST_F(RhiCompute, LuminanceGeometricMean) {
    GLuint scene = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &scene);
    glTextureStorage2D(scene, 1, GL_RGBA32F, 2, 1);
    glTextureParameteri(scene, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(scene, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const float pixels[]{1, 1, 1, 1, 4, 4, 4, 1};
    glTextureSubImage2D(scene, 0, 0, 0, 2, 1, GL_RGBA, GL_FLOAT, pixels);
    RenderResourceRegistry registry;
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.fullscreen.scene.color =
        Rhi::Gl::Resources::import_texture(registry, "lighting_color", scene);
    LuminanceMeterPass meter;
    DispatchTrace trace;
    ASSERT_TRUE(meter.execute(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(
        trace.visibility,
        (std::vector<GLbitfield>{GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT}));
    EXPECT_EQ(Binding(1), 0u);
    float mean = 0;
    ASSERT_NO_FATAL_FAILURE(Consume(meter, &mean, sizeof(mean)));
    EXPECT_NEAR(mean, 2.0f, 0.00001f);
    Capture("luminance.f32", &mean, sizeof(mean));
    ASSERT_TRUE(meter.history_valid());
    const auto exposure = meter.history_state();
    ASSERT_TRUE(exposure.key.has_value());
    // Replace the bright texel with white. Keep the published mean of two and
    // the pending reading of one across all three presentation changes.
    glTextureSubImage2D(scene, 0, 1, 0, 1, 1, GL_RGBA, GL_FLOAT, pixels);
    ASSERT_TRUE(meter.execute(ctx, LUMINUMBRA_SOURCE_ROOT));
    for (const auto reason :
         {HistoryReset::Resize, HistoryReset::WindowModeChange, HistoryReset::RenderScaleChange}) {
        SCOPED_TRACE(static_cast<int>(reason));
        meter.invalidate_history(reason);
        EXPECT_TRUE(meter.history_valid());
        EXPECT_EQ(meter.history_state().key, exposure.key);
        EXPECT_EQ(meter.history_state().last_reset, exposure.last_reset);
    }
    ASSERT_NO_FATAL_FAILURE(Consume(meter, &mean, sizeof(mean)));
    EXPECT_NEAR(mean, 1.0f, 0.00001f);
    ASSERT_TRUE(meter.history_valid());
    EXPECT_NE(meter.history_state().key, exposure.key);
    ASSERT_TRUE(meter.execute(ctx, LUMINUMBRA_SOURCE_ROOT));
    meter.invalidate_history(HistoryReset::WorldSwap);
    EXPECT_FALSE(meter.history_valid());
    glFinish();
    const void* stale = nullptr;
    std::size_t bytes = 0;
    EXPECT_FALSE(meter.consume(&stale, &bytes));
    EXPECT_EQ(stale, nullptr);
    ASSERT_TRUE(meter.execute(ctx, LUMINUMBRA_SOURCE_ROOT));
    ASSERT_NO_FATAL_FAILURE(Consume(meter, &mean, sizeof(mean)));
    EXPECT_TRUE(meter.history_valid());
    meter.destroy();
    glDeleteTextures(1, &scene);
}

TEST_F(RhiCompute, FroxelInjectionAndIntegration) {
    Camera camera;
    camera.Position = {0, -200, 0}; // Every sample stays below the density falloff.
    RenderContext ctx;
    ctx.volumetric_quality = 1;
    ctx.camera = &camera;
    ctx.screen_width = 160;
    ctx.screen_height = 90;
    ctx.sun.direction = glm::vec3(0, 0, 1);
    ctx.sun.color = glm::vec3(0);
    ctx.sky_ambient_color = glm::vec3(1, 2, 4);
    FroxelPass pass;
    DispatchTrace trace;
    ASSERT_TRUE(pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    pass.execute_integrate(ctx);
    EXPECT_EQ(trace.visibility,
              (std::vector<GLbitfield>{GL_SHADER_IMAGE_ACCESS_BARRIER_BIT,
                                       GL_TEXTURE_FETCH_BARRIER_BIT}));
    GLint scatter = 0;
    glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 0, &scatter);
    GLint integrated = 0;
    glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 1, &integrated);
    ASSERT_NE(scatter, 0);
    ASSERT_NE(integrated, 0);
    EXPECT_EQ(static_cast<GLuint>(integrated),
              Luminumbra::Rendering::Rhi::Gl::image_name(pass.integrated_texture()));
    constexpr auto plane = Froxel::kGridX * Froxel::kGridY;
    using Half4 = std::array<std::uint16_t, 4>;
    std::vector<Half4> media(plane * Froxel::kGridZ), sum(media.size());
    const auto bytes = media.size() * sizeof(Half4);
    ReadTexture(static_cast<GLuint>(scatter), 0, GL_RGBA, GL_HALF_FLOAT, media.data(), bytes);
    ReadTexture(static_cast<GLuint>(integrated), 0, GL_RGBA, GL_HALF_FLOAT, sum.data(), bytes);
    Capture("scatter-160x90x64.rgba16f", media.data(), bytes);
    Capture("integrated-160x90x64.rgba16f", sum.data(), bytes);
    const auto unpack = [](const Half4& pixel, std::size_t channel) {
        return glm::unpackHalf1x16(pixel[channel]);
    };
    constexpr float density = 0.010f;
    EXPECT_NEAR(unpack(media.front(), 3), density, 0.00001f);
    float transmittance = 1;
    float integral = 0;
    for (int z = 0; z < Froxel::kGridZ; ++z) {
        const float dz = Froxel::SliceBoundaryDepth(z + 1) - Froxel::SliceBoundaryDepth(z);
        integral += transmittance * dz;
        transmittance *= std::exp(-unpack(media.front(), 3) * dz);
        const auto start = static_cast<std::size_t>(z * plane);
        EXPECT_NEAR(unpack(sum[start], 3), transmittance, 0.001f);
        for (std::size_t c = 0; c < 3; ++c) {
            const float scatter_ref = density * static_cast<float>(1u << c) / (4 * 3.14159265f);
            EXPECT_NEAR(unpack(media[start], c), scatter_ref, 0.000004f);
            EXPECT_NEAR(unpack(sum[start], c), unpack(media.front(), c) * integral, 0.0003f);
        }
        for (std::size_t i = start; i < start + plane; ++i) {
            if (media[i] != media.front() || sum[i] != sum[start])
                FAIL() << "nonuniform medium at " << i;
        }
    }
    // The first slice of the centre ray samples almost exactly the eye height.
    // Keep the same kernels while changing the sun, then rise one scale height.
    const auto eye_density = [&] {
        glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
        std::array<float, 4> pixel{};
        glGetTextureSubImage(static_cast<GLuint>(scatter),
                             0,
                             Froxel::kGridX / 2,
                             Froxel::kGridY / 2,
                             0,
                             1,
                             1,
                             1,
                             GL_RGBA,
                             GL_FLOAT,
                             static_cast<GLsizei>(sizeof(pixel)),
                             pixel.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixel.back();
    };
    ctx.sun.direction = {0, -1, 0};
    ASSERT_TRUE(pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    const float noon = eye_density();
    EXPECT_NEAR(noon, .0018f, .000005f);
    camera.Position.y = 42;
    ASSERT_TRUE(pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_NEAR(eye_density(), noon * std::exp(-1.f), .000005f);
    camera.Position.y = -200;
    ctx.sun.direction = {0, 0, 1};
    ctx.sun.intensity = .35f;
    ASSERT_TRUE(pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_NEAR(eye_density(), noon + (density - noon) * .35f, .00001f);
    ctx.sun.intensity = 0;
    ASSERT_TRUE(pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_NEAR(eye_density(), noon, .000005f);
    ctx.sun.intensity = 1;
    // Replay the warmed kernels with a real depth array and a red-only
    // transmission filter. The projection samples the middle of each layer.
    RenderResourceRegistry registry;
    GLuint arrays[2]{};
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 2, arrays);
    const std::array<float, 4> white{1, 1, 1, 1}, red{1, 0, 0, 1};
    for (auto texture : arrays) {
        glTextureStorage3D(texture, 1, GL_RGBA16F, 4, 4, 4);
        glClearTexImage(
            texture, 0, GL_RGBA, GL_FLOAT, texture == arrays[0] ? white.data() : red.data());
    }
    ctx.registry = &registry;
    ctx.shadow_depth_array = Rhi::Gl::Resources::import_texture(
        registry, "shadow_depth_cascades", arrays[0], Rhi::ViewDimension::Array2D);
    ctx.shadow_tint_array = Rhi::Gl::Resources::import_texture(
        registry, "shadow_tint_cascades", arrays[1], Rhi::ViewDimension::Array2D);
    ctx.frozen_replay = true;
    ctx.sun.color = glm::vec3(1);
    ctx.sky_ambient_color = glm::vec3(0);
    glm::mat4 light(0);
    light[3][3] = 1;
    const std::vector<glm::mat4> matrices(4, light);
    ctx.light_space_matrices = &matrices;
    ASSERT_TRUE(pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    pass.execute_integrate(ctx);
    ReadTexture(static_cast<GLuint>(integrated), 0, GL_RGBA, GL_HALF_FLOAT, sum.data(), bytes);
    Capture("replay-tint-160x90x64.rgba16f", sum.data(), bytes);
    EXPECT_GT(unpack(sum.back(), 0), 0.0f);
    EXPECT_EQ(unpack(sum.back(), 1), 0.0f);
    EXPECT_EQ(unpack(sum.back(), 2), 0.0f);
    glDeleteTextures(2, arrays);
    pass.destroy();
}

TEST_F(RhiCompute, FoliagePrefixCommandAndBladeOrder) {
    FoliageTest::ScopedPass cpu, gpu;
    ASSERT_NO_FATAL_FAILURE(Initialize(cpu.pass(), false));
    ASSERT_NO_FATAL_FAILURE(Initialize(gpu.pass()));
    const auto chunks = Chunks(3); // 384 groups span two prefix blocks.
    Rebuild(cpu.pass(), chunks, 1);
    const auto& reference = cpu.pass().instances();
    ASSERT_FALSE(reference.empty());
    const auto count = static_cast<GLuint>(reference.size());
    DispatchTrace trace;
    Rebuild(gpu.pass(), chunks, 1);
    ASSERT_EQ(trace.visibility.size(), 5u);
    for (std::size_t i = 0; i < 4; ++i)
        EXPECT_EQ(trace.visibility[i], GL_SHADER_STORAGE_BARRIER_BIT);
    EXPECT_EQ(trace.visibility.back(),
              GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT |
                  GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
    EXPECT_EQ(Binding(7), Binding(0));
    std::array<GLuint, 5> command{};
    ReadBuffer(Binding(3), command.data(), sizeof(command));
    EXPECT_EQ(command, (std::array<GLuint, 5>{count, 12, count, 0, 0}));
    Capture("foliage-command.u32", command.data(), sizeof(command));
    std::vector<FoliagePass::InstanceRecord> records(count);
    const auto bytes = records.size() * sizeof(records.front());
    ReadBuffer(Binding(2), records.data(), bytes);
    Capture("foliage-blades.bin", records.data(), bytes);
    for (std::size_t i = 0; i < records.size(); ++i) {
        for (int axis = 0; axis < 3; ++axis)
            ASSERT_EQ(records[i].pos[axis], reference[i].pos[axis]) << i;
        ASSERT_EQ(records[i].phase, reference[i].phase);
        ASSERT_EQ(records[i].facing, reference[i].facing);
    }
}

TEST_F(RhiCompute, LayoutMustCoverLinkedInputsOnce) {
    auto result = CreateCachedComputeProgram(R"glsl(#version 450 core
layout(local_size_x=1) in;
layout(std430, binding=3) buffer Data { float value; };
uniform sampler2D src;
void main() { value = texelFetch(src, ivec2(0), 0).r; }
)glsl");
    ASSERT_TRUE(result.program);
    using namespace Rhi;
    const auto handle = result.program.handle();
    ComputeLayout layout{.buffers = {{3, Access::Write, sizeof(float)}}};
    EXPECT_FALSE(prepare_compute(handle, layout)); // missing sampler
    layout.samples = {{"src", ViewDimension::Image2D}, {"src", ViewDimension::Image2D}};
    EXPECT_FALSE(prepare_compute(handle, layout)); // duplicate sampler
    layout.samples.pop_back();
    layout.buffers.front().binding = 2;
    EXPECT_FALSE(prepare_compute(handle, layout)); // wrong storage binding
    layout.buffers.front().binding = 3;
    EXPECT_TRUE(prepare_compute(handle, layout));
}

TEST_F(RhiCompute, InvalidBindingsLeaveStateAndCommandsUntouched) {
    auto result = CreateCachedComputeProgram(R"glsl(#version 450 core
layout(local_size_x=1) in;
layout(r32f, binding=0) writeonly uniform image2D dst;
layout(std430, binding=0) buffer Data { int values[2]; };
uniform sampler2D src;
uniform int mip;
uniform int n;
void main() {
    imageStore(dst, ivec2(0), texelFetch(src, ivec2(0), mip));
    values[0] = n;
}
)glsl");
    ASSERT_TRUE(result.program);
    const auto handle = result.program.handle();
    using namespace Rhi;
    ASSERT_FALSE(
        prepare_compute(handle, {.buffers = {{1, Access::Read, 4}, {1, Access::Read, 4}}}));
    ASSERT_FALSE(prepare_compute(handle, {.buffers = {{8, Access::Read, 4}}}));
    ASSERT_FALSE(prepare_compute(
        handle,
        {.samples = {{"src", ViewDimension::Volume3D}}, .buffers = {{0, Access::Write, 8}}}));
    ASSERT_TRUE(prepare_compute(handle,
                                {.samples = {{"src", ViewDimension::Image2D, false, "mip"}},
                                 .images = {{ImageFormat::R32Float, Access::Write}},
                                 .buffers = {{0, Access::Write, 8}},
                                 .constants = {{"n", ValueType::Int}}}));
    EXPECT_FALSE(prepare_compute(handle, {}));
    RenderResourceRegistry registry, other;
    StorageImage image;
    ASSERT_TRUE(image.allocate({ImageFormat::R32Float, 4, 4, 1, 3}, "checked.image"));
    StorageBuffer buffer;
    ASSERT_TRUE(buffer.allocate(8, "checked.storage"));
    const auto stale_buffer = buffer.handle();
    ASSERT_TRUE(buffer.allocate(4, "checked.storage"));
    SampleView source[]{{image.handle(), 0}};
    StorageView output[]{{image.handle(), 1, NextUse::Sample}};
    BufferView storage[]{{stale_buffer, NextUse::Storage}};
    ComputeValue constants[]{1};
    ComputeDispatch cmd{.program = handle,
                        .x = 1,
                        .resources = &registry,
                        .samples = source,
                        .images = output,
                        .buffers = storage,
                        .constants = constants};
    DispatchTrace trace;
    auto& encoder = current_device().graphics();
    EXPECT_FALSE(encoder.dispatch(cmd)); // retired buffer generation
    storage[0].buffer = buffer.handle();
    EXPECT_FALSE(encoder.dispatch(cmd)); // live but too small
    ASSERT_TRUE(buffer.allocate(8, "checked.storage"));
    storage[0].buffer = buffer.handle();
    output[0].level = 0;
    EXPECT_FALSE(encoder.dispatch(cmd)); // feedback
    output[0].level = 3;
    EXPECT_FALSE(encoder.dispatch(cmd)); // out of range
    output[0].level = 1;
    output[0].after = NextUse::None;
    EXPECT_FALSE(encoder.dispatch(cmd)); // undeclared write visibility
    output[0].after = NextUse::Sample;
    storage[0].after = NextUse::None;
    EXPECT_FALSE(encoder.dispatch(cmd)); // buffer writes also need visibility
    storage[0].after = NextUse::Sample;
    EXPECT_FALSE(encoder.dispatch(cmd)); // not a sampled resource
    storage[0].after = NextUse::Indirect;
    EXPECT_FALSE(encoder.dispatch(cmd)); // not an indirect argument allocation
    storage[0].after = NextUse::Storage;
    {
        const Gl::BorrowedBuffer copy_source(Gl::buffer_name(buffer.handle()), 8);
        storage[0].buffer = copy_source.handle();
        EXPECT_FALSE(encoder.dispatch(cmd)); // copy access alone is insufficient
        storage[0].buffer = buffer.handle();
    }
    source[0].texture = Gl::Resources::import_texture(other, "foreign", 7);
    EXPECT_FALSE(encoder.dispatch(cmd));
    source[0].texture = Gl::Resources::import_texture(registry, "wrong", 7, ViewDimension::Array2D);
    EXPECT_FALSE(encoder.dispatch(cmd));
    source[0].texture = image.handle();
    constants[0] = 1.0f;
    EXPECT_FALSE(encoder.dispatch(cmd));
    constants[0] = 1;
    cmd.x = 0;
    EXPECT_FALSE(encoder.dispatch(cmd));
    cmd.x = 1;
    cmd.samples = {};
    EXPECT_FALSE(encoder.dispatch(cmd));
    cmd.samples = source;
    EXPECT_TRUE(trace.visibility.empty());
    EXPECT_EQ(Binding(0), 0u);
    GLint current = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &current);
    EXPECT_EQ(current, 0);
    ASSERT_TRUE(encoder.dispatch(cmd));
    image.reset();
    EXPECT_FALSE(encoder.dispatch(cmd));
    ASSERT_TRUE(image.allocate({ImageFormat::R32Float, 4, 4, 1, 3}, "replacement"));
    source[0].texture = image.handle();
    EXPECT_FALSE(encoder.dispatch(cmd));
    output[0].texture = image.handle();
    result.program.reset();
    EXPECT_FALSE(encoder.dispatch(cmd));
    EXPECT_EQ(trace.visibility.size(), 1u);
}

GLenum GLAPIENTRY Timeout(GLsync, GLbitfield, GLuint64 timeout) {
    EXPECT_EQ(timeout, 0u);
    return GL_TIMEOUT_EXPIRED;
}

TEST_F(RhiCompute, WindowCountsStayWithTheirSubmittedCommand) {
    FoliageTest::ScopedPass cpu, gpu;
    ASSERT_NO_FATAL_FAILURE(Initialize(cpu.pass(), false));
    ASSERT_NO_FATAL_FAILURE(Initialize(gpu.pass()));
    const auto chunks = Chunks(2);
    Rebuild(cpu.pass(), chunks, 1);
    Rebuild(gpu.pass(), chunks, 1);
    FoliagePass::CountReadback snapshot;
    gpu.pass().observe_counts(snapshot);
    Rebuild(gpu.pass(), {}, 2);
    const auto wait = glad_glClientWaitSync;
    glad_glClientWaitSync = Timeout;
    EXPECT_FALSE(snapshot.consume());
    glad_glClientWaitSync = wait;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto counts = snapshot.consume();
    while (!counts && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        counts = snapshot.consume();
    }
    if (!counts.has_value())
        FAIL() << "the count readback did not arrive";
    EXPECT_TRUE(counts->gpu);
    EXPECT_EQ(counts->instances, cpu.pass().instances().size());
    EXPECT_GT(counts->instances, 0u);
}

} // namespace
