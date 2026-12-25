#include "../fixtures/TerrainFixtureParams.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/GBuffer.h"
#include "rendering/RenderPipeline.h"
#include "rendering/passes/FarWorldPassUniforms.h"
#include "rendering/rhi/Replay.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_far_fixture.h"
#include "rhi_program_probe.h"

namespace Luminumbra::TestSupport::Far {
namespace {
using namespace Rendering;

// Touch objects other than those bound at entry. Restoring only the context's
// bindings, or taking a new snapshot on the second write, must fail here.
void journal(MigrationCapture& capture, unsigned& draws) {
    Target target;
    Sources files;
    auto shader = files.compile(R"(#version 450 core
void main(){gl_Position=vec4(gl_VertexID==1?3:-1,gl_VertexID==2?3:-1,0.5,1);}
)",
                                R"(#version 450 core
uniform int tag;
uniform int u_useInstanceOrigin;
layout(location=0) out vec4 color;
layout(location=1) out uint material;
void main(){color=vec4(float(tag)/8,1,0,1);material=uint(tag+u_useInstanceOrigin);}
)");
    ASSERT_TRUE(shader.IsValid());
    shader.use();
    const auto program = RenderProbe::Program(shader.handle());
    const GLint location = glGetUniformLocation(program, "tag");
    ASSERT_GE(location, 0);
    FarWorldPassUniforms parameters;
    parameters.Cache(shader);
    glUniform1i(location, 1);
    GLuint vao = 0, buffer = 0, fbo = 0;
    glCreateVertexArrays(1, &vao);
    glCreateFramebuffers(1, &fbo);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, target.images[0], 0);
    glCreateBuffers(1, &buffer);
    glNamedBufferData(buffer, 4096, nullptr, GL_STATIC_DRAW);
    glVertexArrayElementBuffer(vao, buffer);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 7, buffer, 1024, 512);
    glBindBufferRange(GL_UNIFORM_BUFFER, 2, buffer, 2048, 256);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buffer);
    const auto render = [&](const std::string& label) {
        target.clear();
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++draws;
        Pixels pixels;
        pixels.read(capture, label);
        glBindVertexArray(0);
        return pixels;
    };
    const auto live = render("live");
    ASSERT_EQ(live.material.front(), 1u);
    auto access = Rhi::make_replay_state();
    for (bool unwind : {false, true}) {
        const std::string label = unwind ? "unwind" : "success";
        bool replay = false;
        struct Stop {};
        try {
            RunFarWorldReplay(
                *access,
                [&] {
                    return [&]() noexcept {
                        replay = false;
                    };
                },
                [&] { replay = true; },
                [&] {
                    for (int pass = 2; pass <= 3; ++pass) {
                        PreserveReplayObject(ReplayObjectKind::VertexArray, vao);
                        glVertexArrayElementBuffer(vao, 0);
                        PreserveReplayObject(ReplayObjectKind::Framebuffer, fbo);
                        glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, target.images[1], 0);
                        shader.use();
                        glUniform1i(location, pass);
                        parameters.UseInstanceOrigin(true);
                    }
                    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, 0);
                    glBindBufferBase(GL_UNIFORM_BUFFER, 2, 0);
                    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
                    const auto frozen = render(label + "_frozen");
                    EXPECT_NE(frozen, live);
                    EXPECT_EQ(frozen.material.front(), 4u);
                    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                    glBindVertexArray(vao);
                    glDisable(GL_DEPTH_TEST);
                    glPixelStorei(GL_UNPACK_SKIP_ROWS, 3);
                    glUseProgram(0);
                    if (unwind)
                        throw Stop{};
                });
            EXPECT_FALSE(unwind);
        } catch (const Stop&) {
            EXPECT_TRUE(unwind);
        }
        EXPECT_FALSE(replay);
        EXPECT_EQ(active_replay_state(), nullptr);
        EXPECT_EQ(binding(GL_VERTEX_ARRAY_BINDING), 0u);
        EXPECT_EQ(binding(GL_DRAW_FRAMEBUFFER_BINDING), target.fbo);
        EXPECT_EQ(binding(GL_READ_FRAMEBUFFER_BINDING), target.fbo);
        EXPECT_EQ(binding(GL_CURRENT_PROGRAM), program);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(binding(GL_UNPACK_SKIP_ROWS), 0u);
        EXPECT_EQ(binding(GL_DRAW_INDIRECT_BUFFER_BINDING), buffer);
        EXPECT_EQ(binding(GL_SHADER_STORAGE_BUFFER_BINDING), 0u);
        EXPECT_EQ(binding(GL_UNIFORM_BUFFER_BINDING), 0u);
        GLint value = 0;
        glGetVertexArrayiv(vao, GL_ELEMENT_ARRAY_BUFFER_BINDING, &value);
        EXPECT_EQ(static_cast<GLuint>(value), buffer);
        glGetNamedFramebufferAttachmentParameteriv(
            fbo, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &value);
        EXPECT_EQ(static_cast<GLuint>(value), target.images[0]);
        glGetUniformiv(program, location, &value);
        EXPECT_EQ(value, 1);
        glGetUniformiv(program, glGetUniformLocation(program, "u_useInstanceOrigin"), &value);
        EXPECT_EQ(value, 0);
        const auto indexed = [](GLenum name, GLuint slot) {
            GLint64 data = 0;
            glGetInteger64i_v(name, slot, &data);
            return data;
        };
        EXPECT_EQ(indexed(GL_SHADER_STORAGE_BUFFER_BINDING, 7), buffer);
        EXPECT_EQ(indexed(GL_SHADER_STORAGE_BUFFER_START, 7), 1024);
        EXPECT_EQ(indexed(GL_SHADER_STORAGE_BUFFER_SIZE, 7), 512);
        EXPECT_EQ(indexed(GL_UNIFORM_BUFFER_BINDING, 2), buffer);
        EXPECT_EQ(indexed(GL_UNIFORM_BUFFER_START, 2), 2048);
        EXPECT_EQ(indexed(GL_UNIFORM_BUFFER_SIZE, 2), 256);
        EXPECT_EQ(render(label + "_next"), live);
    }
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    glUseProgram(0);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
}

// Count the actual entry points used by this empty live world and legacy
// terrain, including the frozen passes where CPU accounting is suppressed.
template<auto& entry, class Signature = std::remove_reference_t<decltype(entry)>>
struct Calls;
template<auto& entry, class... Args>
struct Calls<entry, void(APIENTRY*)(Args...)> {
    static inline std::remove_reference_t<decltype(entry)> original;
    static inline unsigned count;
    static void APIENTRY submit(Args... args) {
        ++count;
        original(args...);
    }
    Calls() {
        count = 0;
        original = std::exchange(entry, submit);
    }
    ~Calls() {
        entry = original;
    }
};

struct Frame {
    std::vector<std::uint32_t> pixels;
    std::array<std::vector<std::byte>, 7> planes;
    bool operator==(const Frame&) const = default;
};

void gbuffer_planes(MigrationCapture& capture,
                    const RenderPipeline& pipeline,
                    const std::string& label,
                    Frame& result) {
    const auto& g = pipeline.gbuffer();
    ASSERT_NE(g.owner, nullptr);
    ASSERT_NE(RenderProbe::Framebuffer(g), 0u);
    EXPECT_EQ(g.owner->fbo("gbuffer_fbo"), g.target);
    EXPECT_EQ(glCheckNamedFramebufferStatus(RenderProbe::Framebuffer(g), GL_FRAMEBUFFER),
              GL_FRAMEBUFFER_COMPLETE);
    std::size_t index = 0;
    const auto plane = [&](GLuint texture,
                           const char* name,
                           GLenum format,
                           GLenum type,
                           const char* layout,
                           unsigned pixel_bytes) {
        SCOPED_TRACE(label + name);
        ASSERT_NE(texture, 0u);
        EXPECT_EQ(Rhi::Gl::Resources::name(*g.owner, g.images[index]), texture);
        GLint w = 0, h = 0;
        glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_WIDTH, &w);
        glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_HEIGHT, &h);
        ASSERT_EQ(w, static_cast<GLint>(pipeline.internal_width()));
        ASSERT_EQ(h, static_cast<GLint>(pipeline.internal_height()));
        const unsigned stride = static_cast<unsigned>(w) * pixel_bytes;
        auto& bytes = result.planes[index++];
        bytes.resize(stride * static_cast<unsigned>(h));
        glGetTextureImage(
            texture, 0, format, type, static_cast<GLsizei>(bytes.size()), bytes.data());
        capture.plane(label + name,
                      static_cast<unsigned>(w),
                      static_cast<unsigned>(h),
                      layout,
                      stride,
                      bytes);
    };
    if (RenderProbe::Name(g, g.authored()))
        plane(RenderProbe::Name(g, g.position()), "_position", GL_RGB, GL_FLOAT, "RGB32F", 12);
    else
        plane(RenderProbe::Name(g, g.position()), "_position", GL_RGB, GL_HALF_FLOAT, "RGB16F", 6);
    plane(RenderProbe::Name(g, g.normal()), "_normal", GL_RGBA, GL_UNSIGNED_BYTE, "RGBA8", 4);
    plane(RenderProbe::Name(g, g.albedo()), "_albedo", GL_RGBA, GL_UNSIGNED_BYTE, "RGBA8", 4);
    plane(RenderProbe::Name(g, g.material()), "_material", GL_RG, GL_HALF_FLOAT, "RG16F", 4);
    plane(RenderProbe::Name(g, g.motion()), "_motion", GL_RG, GL_HALF_FLOAT, "RG16F", 4);
    plane(RenderProbe::DepthImage(g), "_depth", GL_DEPTH_COMPONENT, GL_FLOAT, "D32F", 4);
    if (RenderProbe::Name(g, g.authored()))
        plane(
            RenderProbe::Name(g, g.authored()), "_authored", GL_RGBA, GL_HALF_FLOAT, "RGBA16F", 8);
}

enum class ResizeOrder {
    Native,
    ResizeFirst,
    ScaleFirst
};

void paired_frame(MigrationCapture& capture,
                  unsigned& draws,
                  unsigned& dispatches,
                  std::string& state,
                  ResizeOrder order) {
    const std::string prefix = order == ResizeOrder::Native        ? ""
                               : order == ResizeOrder::ResizeFirst ? "scaled_"
                                                                   : "scale_first_";
    SCOPED_TRACE(prefix);
    const ReplayRollback reset_clock([saved = Client::presentation_clock()]() noexcept {
        Client::presentation_clock() = saved;
    });
    Client::presentation_clock().set_capture_tick(30, 30);
    JobSystem jobs;
    jobs.startup(1);
    auto params = Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.height_offset = -12;
    params.caves_enabled = params.island_mask_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({-256, 80, -256}, {0, 1, 0}, -90, -16);
    Camera moved({-200, 80, -256}, {0, 1, 0}, -90, -16);
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_render_scale(1.f);
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.attach_farlod_job_system(&jobs);
    pipeline.set_far_lod_enabled(true);
    pipeline.set_taau_enabled(true);
    pipeline.set_exposure_override(1);
    Calls<glDrawArrays> arrays;
    Calls<glDrawElements> elements;
    Calls<glDispatchCompute> compute;
    Calls<glQueryCounter> queries;
    const auto frame = [&] {
        pipeline.render_frame(registry, world, camera, 1.f / 30);
        pipeline.wait_for_world_readers();
    };
    const auto read = [&](const std::string& name) {
        const std::string label = prefix + name;
        const auto entry = binding(GL_READ_FRAMEBUFFER_BINDING);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadBuffer(GL_BACK);
        const auto w = pipeline.screen_width(), h = pipeline.screen_height();
        Frame result;
        auto& pixels = result.pixels;
        pixels.resize(w * h);
        glReadPixels(0,
                     0,
                     static_cast<GLsizei>(w),
                     static_cast<GLsizei>(h),
                     GL_RGBA,
                     GL_UNSIGNED_BYTE,
                     pixels.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, entry);
        capture.plane(label, w, h, "RGBA8", w * 4, std::as_bytes(std::span(pixels)));
        gbuffer_planes(capture, pipeline, label, result);
        return result;
    };
    for (int i = 0; i < 4; ++i)
        frame();
    if (order != ResizeOrder::Native) {
        if (order == ResizeOrder::ResizeFirst)
            pipeline.on_resize(52, 35);
        pipeline.set_render_scale(.7f);
        if (order == ResizeOrder::ScaleFirst)
            pipeline.on_resize(52, 35);
        ASSERT_EQ(pipeline.internal_width(), 36u);
        // 35 * .7f lands on a half pixel. Both orders must round as at startup.
        EXPECT_EQ(pipeline.internal_height(), 25u);
        EXPECT_FALSE(pipeline.render_far_world_off_pair(camera));
        // The size change drops the previous view, so its first frame has no motion.
        // Publish one, then move to give the motion attachment a nonzero signal as well.
        frame();
        camera.Position.x += 2.f;
        frame();
    }
    const auto on = read("on");
    const auto jitter = pipeline.taau_jitter_ndc();
    const auto trace = pipeline.frame_stage_trace();
    const auto number = pipeline.far_world_render_frame();
    ASSERT_FALSE(trace.empty());
    for (const auto& stage : trace)
        state += ":" + stage;
    const auto stats = pipeline.get_last_render_pass_stats();
    ASSERT_GT(stats.far_region_draws, 0u);
    ASSERT_GT(stats.far_indices_drawn, 0u);
    state += "/" + std::to_string(stats.far_region_draws) + "/" +
             std::to_string(stats.far_indices_drawn);
    const auto uploads = pipeline.get_last_mesh_upload_stats().terrain_uploads;
    const unsigned issued = queries.count;
    const unsigned before = arrays.count + elements.count;
    EXPECT_FALSE(pipeline.render_far_world_off_pair(moved));
    EXPECT_EQ(read("refused"), on);
    EXPECT_EQ(arrays.count + elements.count, before);
    ASSERT_TRUE(pipeline.render_far_world_off_pair(camera));
    const auto off = read("off");
    EXPECT_NE(on.pixels, off.pixels);
    if (order != ResizeOrder::Native) {
        for (std::size_t i = 0; i < 6; ++i)
            EXPECT_NE(on.planes[i], off.planes[i]) << "G-buffer attachment " << i;
    }
    EXPECT_GT(arrays.count + elements.count, before);
    ASSERT_TRUE(pipeline.render_far_world_off_pair(camera));
    EXPECT_EQ(read("repeated"), off);
    EXPECT_TRUE(pipeline.taau_history_valid());
    EXPECT_EQ(pipeline.taau_jitter_ndc(), jitter);
    EXPECT_EQ(pipeline.frame_stage_trace(), trace);
    EXPECT_EQ(pipeline.far_world_render_frame(), number);
    EXPECT_EQ(queries.count, issued);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().far_indices_drawn, stats.far_indices_drawn);
    EXPECT_EQ(pipeline.get_last_mesh_upload_stats().terrain_uploads, uploads);
    frame();
    read("next_frame");
    EXPECT_NE(pipeline.taau_jitter_ndc(), jitter);
    draws += arrays.count + elements.count;
    dispatches += compute.count;
    pipeline.shutdown();
    jobs.shutdown();
}

TEST(RhiMigration, ReplayUnwindAndNextFrame) {
    luminumbra_shieldrt::HiddenGlContext context("Frozen replay");
    if (!context.ready())
        GTEST_SKIP() << context.error();
    using luminumbra_shieldrt::GlString;
    MigrationCapture capture(GlString(GL_RENDERER), GlString(GL_VERSION));
    unsigned draws = 0;
    journal(capture, draws);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    unsigned dispatches = 0;
    std::string state = "live-refusal-frozen-repeat-unwind-next";
    for (const auto order :
         {ResizeOrder::Native, ResizeOrder::ResizeFirst, ResizeOrder::ScaleFirst}) {
        paired_frame(capture, draws, dispatches, state, order);
        ASSERT_FALSE(testing::Test::HasFatalFailure());
    }
    capture.finish(draws, dispatches, state, glGetError());
}
} // namespace
} // namespace Luminumbra::TestSupport::Far
