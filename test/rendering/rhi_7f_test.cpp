#include "../performance/shieldrt_gl_harness.h"
#include "compute_readback.h"
#include "foliage_rebuild_fixture.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/rhi/DebugGroups.h"
#include "rendering/rhi/FoliageDraw.h"
#include "rhi_migration_capture.h"
#include "rhi_program_probe.h"

#include <algorithm>
#include <array>
#include <glm/gtc/packing.hpp>
#include <utility>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::TestSupport::MigrationCapture;
using Blade = FoliagePass::InstanceRecord;

GLint state(GLenum key) {
    GLint value = -1;
    glGetIntegerv(key, &value);
    return value;
}

// Observe the actual submissions, including the partition of the original draw.
// Never let an incorrect offset make the driver interpret the append counter as
// a vertex count or read beyond the five-word store.
struct BladeProbe {
    static inline PFNGLDRAWARRAYSINDIRECTPROC indirect;
    static inline PFNGLDRAWARRAYSINSTANCEDPROC instanced;
    static inline PFNGLDRAWARRAYSINSTANCEDBASEINSTANCEPROC range;
    static inline PFNGLGETBOOLEANVPROC boolean;
    static inline bool occupied;
    static inline unsigned draws, commands, next, samples;
    static inline GLuint command;

    static void check(GLenum mode) {
        ++draws;
        EXPECT_EQ(mode, GL_TRIANGLES);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_BLEND));
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GEQUAL);
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
        EXPECT_EQ(state(GL_BLEND_SRC_RGB), GL_SRC_ALPHA);
        EXPECT_EQ(state(GL_BLEND_DST_RGB), GL_ONE_MINUS_SRC_ALPHA);
    }
    static void APIENTRY submit(GLenum mode, const void* offset) {
        check(mode);
        ++commands;
        command = static_cast<GLuint>(state(GL_DRAW_INDIRECT_BUFFER_BINDING));
        ASSERT_NE(command, 0u);
        ASSERT_EQ(reinterpret_cast<std::uintptr_t>(offset), sizeof(GLuint));
        indirect(mode, offset);
    }
    static void APIENTRY cpu(GLenum mode, GLint first, GLsizei count, GLsizei instances) {
        check(mode);
        EXPECT_EQ(first, 0);
        EXPECT_EQ(count, 12);
        EXPECT_GT(instances, 0);
        next = static_cast<unsigned>(instances);
        instanced(mode, first, count, instances);
    }
    static void APIENTRY
    split(GLenum mode, GLint first, GLsizei count, GLsizei instances, GLuint base) {
        check(mode);
        EXPECT_EQ(first, 0);
        EXPECT_EQ(count, 12);
        EXPECT_EQ(base, next);
        next += static_cast<unsigned>(instances);
        if (state(GL_TRANSFORM_FEEDBACK_ACTIVE)) {
            EXPECT_EQ(instances, 64);
            ++samples;
        }
        range(mode, first, count, instances, base);
    }
    static void APIENTRY query(GLenum name, GLboolean* value) {
        boolean(name, value);
        if (occupied && name == GL_TRANSFORM_FEEDBACK_ACTIVE)
            *value = GL_TRUE;
    }
    BladeProbe() {
        draws = commands = next = samples = command = 0;
        occupied = false;
        indirect = std::exchange(glDrawArraysIndirect, submit);
        instanced = std::exchange(glDrawArraysInstanced, cpu);
        range = std::exchange(glDrawArraysInstancedBaseInstance, split);
        boolean = std::exchange(glGetBooleanv, query);
    }
    ~BladeProbe() {
        glDrawArraysIndirect = indirect;
        glDrawArraysInstanced = instanced;
        glDrawArraysInstancedBaseInstance = range;
        glGetBooleanv = boolean;
    }
};

struct BladeScene {
    MigrationCapture& capture;
    RenderResourceRegistry registry;
    LightingPass lighting;
    Camera camera{{8, 12.4f, 8}, {0, 1, 0}, 35, -18};
    RenderContext ctx;
    GLuint occluder = 0, vao = 0;
    unsigned width = 0, height = 0;

    explicit BladeScene(MigrationCapture& recorder)
        : capture(recorder) {
        camera.Zoom = 60;
        ctx.screen_width = 96;
        ctx.screen_height = 72;
        ctx.sun.direction = {0, -1, 0};
        ctx.sun.color = {1, 1, 1};
        ctx.sun.intensity = 1;
        ctx.moon_light_dir = {0, -1, 0};
        ctx.sky_ambient_color = {.2f, .2f, .2f};
        ctx.time_seconds = 2.5f;
        ctx.exposure = 1;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glCreateVertexArrays(1, &vao);
        occluder = glCreateProgram();
        const auto attach = [&](GLenum stage, const char* source) {
            const auto shader = glCreateShader(stage);
            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);
            glAttachShader(occluder, shader);
            glDeleteShader(shader);
        };
        attach(GL_VERTEX_SHADER, R"(#version 450 core
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1);
    gl_Position = vec4(p, .875, 1);
})");
        attach(GL_FRAGMENT_SHADER, R"(#version 450 core
layout(location=0) out vec4 color;
void main() { color = vec4(.75, .25, .5, 1); })");
        glLinkProgram(occluder);
        GLint linked = 0;
        glGetProgramiv(occluder, GL_LINK_STATUS, &linked);
        EXPECT_EQ(linked, GL_TRUE);
    }
    ~BladeScene() {
        glUseProgram(0);
        glDeleteVertexArrays(1, &vao);
        glDeleteProgram(occluder);
        lighting.destroy_lighting_fbo(registry);
    }
    void resize(unsigned scale) {
        if (width)
            lighting.destroy_lighting_fbo(registry);
        width = ctx.internal_width = ctx.screen_width / scale;
        height = ctx.internal_height = ctx.screen_height / scale;
        lighting.init_lighting_fbo(registry, width, height);
        ctx.registry = &registry;
        ctx.fullscreen.scene = lighting.lighting_fbo().scene;
        ASSERT_NE(RenderProbe::Name(ctx, ctx.fullscreen.scene.target), 0u);
    }
    void frame(FoliagePass& pass, const std::string& label, bool external = false) {
        SCOPED_TRACE(label);
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Name(ctx, ctx.fullscreen.scene.target));
        glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        glClearColor(0, 0, 0, 0);
        glClearDepth(0);
        glDepthMask(GL_TRUE);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, static_cast<GLsizei>(width / 2), static_cast<GLsizei>(height));
        glBindVertexArray(vao);
        glUseProgram(occluder);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glDisable(GL_SCISSOR_TEST);
        glBindVertexArray(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(1, 2, 3, 4);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        const auto before = BladeProbe::draws;
        BladeProbe::next = 0;
        ctx.registry = &registry;
        if (external) {
            glDisable(GL_CULL_FACE);
            pass.execute_external(ctx, camera);
        } else {
            glEnable(GL_CULL_FACE);
            pass.execute(ctx, camera, {.cull_enabled = 1});
        }
        EXPECT_EQ(Rhi::debug_group_depth(), 0);
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), external ? GL_FALSE : GL_TRUE);
        if (pass.enabled()) {
            EXPECT_GT(BladeProbe::draws, before);
            EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING),
                      static_cast<GLint>(RenderProbe::Name(ctx, ctx.fullscreen.scene.target)));
            EXPECT_EQ(state(GL_READ_FRAMEBUFFER_BINDING),
                      static_cast<GLint>(RenderProbe::Name(ctx, ctx.fullscreen.scene.target)));
            EXPECT_EQ(state(GL_CURRENT_PROGRAM),
                      static_cast<GLint>(RenderProbe::Program(pass.shader()->handle())));
            EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
            EXPECT_EQ(state(GL_DRAW_INDIRECT_BUFFER_BINDING), 0);
            EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
            EXPECT_FALSE(glIsEnabled(GL_BLEND));
            EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
            EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
            std::array<GLint, 4> viewport{};
            glGetIntegerv(GL_VIEWPORT, viewport.data());
            EXPECT_EQ(viewport,
                      (std::array<GLint, 4>{
                          0, 0, static_cast<GLint>(width), static_cast<GLint>(height)}));
        } else {
            EXPECT_EQ(BladeProbe::draws, before);
            EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER,
                              RenderProbe::Name(ctx, ctx.fullscreen.scene.target));
        }
        std::vector<std::uint16_t> color(width * height * 4);
        std::vector<float> depth(width * height);
        const auto w = static_cast<GLsizei>(width), h = static_cast<GLsizei>(height);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_HALF_FLOAT, color.data());
        glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        unsigned blades = 0, edges = 0;
        for (unsigned i = 0; i < depth.size(); ++i) {
            const auto alpha = glm::unpackHalf1x16(color[i * 4 + 3]);
            if (i % width < width / 2) {
                ASSERT_EQ(depth[i], .875f);
                ASSERT_EQ(alpha, 1);
                ASSERT_EQ(color[i * 4], glm::packHalf1x16(.75f));
            } else if (depth[i] > 0) {
                ++blades;
                ASSERT_GT(alpha, 0);
                if (alpha < 1)
                    ++edges;
            } else {
                ASSERT_EQ(alpha, 0);
            }
        }
        EXPECT_EQ(blades > 0, pass.enabled());
        EXPECT_EQ(edges > 0, pass.enabled());
        capture.plane(
            label + "_lit", width, height, "RGBA16F", width * 8, std::as_bytes(std::span(color)));
        capture.plane(
            label + "_depth", width, height, "D32F", width * 4, std::as_bytes(std::span(depth)));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    void records(FoliagePass& pass, const std::string& label, bool gpu) {
        const auto count = pass.instances().size();
        ASSERT_GT(count, 0u);
        ASSERT_EQ(pass.frame_instance_count(), count);
        ASSERT_EQ(pass.frame_instance_count_generation(), pass.build_generation());
        GLint buffer = 0;
        glGetVertexArrayIndexediv(pass.vao(), 0, GL_VERTEX_BINDING_BUFFER, &buffer);
        ASSERT_GT(buffer, 0);
        std::vector<Blade> data(count);
        const auto bytes = std::as_bytes(std::span(data));
        glGetNamedBufferSubData(
            static_cast<GLuint>(buffer), 0, static_cast<GLsizeiptr>(bytes.size()), data.data());
        EXPECT_TRUE(std::ranges::equal(bytes, std::as_bytes(std::span(pass.instances()))));
        capture.plane(
            label + "_records", static_cast<unsigned>(count), 1, "Blade40", bytes.size(), bytes);
        if (!gpu) {
            EXPECT_EQ(BladeProbe::next, count);
            return;
        }
        std::array<GLuint, 5> command{};
        glGetNamedBufferSubData(BladeProbe::command, 0, sizeof(command), command.data());
        EXPECT_GT(command[0], 0u);
        EXPECT_EQ(command[1], 12u);
        EXPECT_EQ(command[2], std::min<std::size_t>(command[0], FoliagePass::kMaxInstances));
        EXPECT_EQ(command[2], count);
        EXPECT_EQ(command[3], 0u);
        EXPECT_EQ(command[4], 0u);
        capture.plane(
            label + "_command", 5, 1, "U32", sizeof(command), std::as_bytes(std::span(command)));
    }
};

void check_feedback(BladeScene& scene,
                    FoliagePass& pass,
                    unsigned phase,
                    const std::string& label) {
    const auto proof = pass.qualification_evidence();
    EXPECT_TRUE(proof.rebuild.byte_equal);
    EXPECT_EQ(proof.gl_renderer, luminumbra_shieldrt::GlString(GL_RENDERER));
    ASSERT_EQ(proof.gpu.size(), phase * 32);
    const auto& sample = proof.vertices[phase - 1];
    ASSERT_EQ(sample.vertices.size(), 64u * 12);
    EXPECT_EQ(sample.source_frame + 1, sample.available_frame);
    EXPECT_EQ(sample.generation, pass.instance_generation());
    EXPECT_EQ(sample.instance_hash, pass.instance_hash());
    EXPECT_EQ(sample.shader_time, 1);
    // Timestamps can arrive late. Each query still belongs to its original
    // frame and blade generation, before the busy and capture frames.
    const auto queries = std::span(proof.gpu).last(32);
    for (std::size_t i = 0; i < queries.size(); ++i) {
        const auto& query = queries[i];
        EXPECT_EQ(query.phase, phase);
        EXPECT_EQ(query.source_frame + 33 - i, sample.source_frame);
        EXPECT_EQ(query.generation, sample.generation);
        EXPECT_EQ(query.instance_generation, sample.generation);
        EXPECT_EQ(query.instance_count, pass.instances().size());
    }
    for (unsigned i = 0; i < 64; ++i) {
        const auto& blade = pass.instances().at(sample.first_instance + i);
        for (unsigned corner : {0u, 6u}) {
            const auto& base = sample.vertices[i * 12 + corner];
            const auto& tip = sample.vertices[i * 12 + corner + 2];
            ASSERT_EQ(base[3], 0);
            ASSERT_EQ(tip[3], 1);
            ASSERT_NEAR(base[1], blade.pos[1], .0001f);
            ASSERT_NEAR(tip[1], blade.pos[1] + blade.size[1], .0001f);
            if (phase == 2 && blade.color[3]) {
                ASSERT_GT(tip[0], base[0]);
            } else {
                ASSERT_EQ(tip[0], base[0]);
            }
        }
    }
    const auto bytes = std::as_bytes(std::span(sample.vertices));
    scene.capture.plane(label + "_vertices", 12, 64, "8xF32", 12 * 8 * sizeof(float), bytes);
    const std::array tags{
        sample.source_frame, sample.available_frame, sample.generation, sample.instance_hash};
    scene.capture.plane(label + "_tags", 4, 1, "U64", sizeof(tags), std::as_bytes(std::span(tags)));
}

void run_path(BladeScene& scene, bool gpu) {
    const std::string path = gpu ? "gpu" : "cpu";
    SCOPED_TRACE(path);
    FoliageTest::ScopedPass owner;
    auto& pass = owner.pass();
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    if (gpu) {
        pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.gpu_scatter_active());
    }
    ASSERT_TRUE(pass.shader()->IsValid());
    ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                      "data/common/foliage/scatter_set.json"));
    pass.set_density_scale(1.6f);
    pass.set_fade_distances(100, 200);
    pass.set_evidence_enabled(true);
    std::vector<FoliagePass::ChunkScatter> chunks;
    for (int x = 3; x >= -3; --x)
        for (int z = 3; z >= -3; --z) {
            FoliagePass::ChunkScatter chunk;
            chunk.chunk_xz = {x, z};
            chunk.origin = {static_cast<float>(x) * 32, 0, static_cast<float>(z) * 32};
            chunk.density = 1;
            chunk.biome_id = 1;
            chunks.push_back(chunk);
        }
    std::uint64_t frame = 0;
    const auto rebuild = [&](unsigned phase) {
        pass.set_evidence_frame(++frame, phase);
        pass.rebuild_instances(
            chunks,
            +[](void*, float, float) { return FoliagePass::SurfaceSample{10, 0, 1, true}; },
            nullptr,
            scene.camera.Position,
            FoliagePass::Preparation::Complete);
        glFinish(); // Complete the real copies before the next nonblocking poll.
    };
    scene.resize(2);
    rebuild(1);
    FoliagePass::CountReadback capped;
    pass.observe_counts(capped);
    rebuild(1);
    ASSERT_EQ(pass.instances().size(), FoliagePass::kMaxInstances);
    ASSERT_NO_FATAL_FAILURE(scene.frame(pass, path + "_cap"));
    ASSERT_NO_FATAL_FAILURE(scene.records(pass, path + "_cap", gpu));
    const auto old = pass.shader()->handle();
    ASSERT_TRUE(pass.shader()->Reload());
    ASSERT_NE(pass.shader()->handle(), old);
    const auto center = chunks.at(chunks.size() / 2);
    chunks.assign(1, center);
    scene.resize(1);
    rebuild(1);
    EXPECT_EQ(pass.frame_instance_count_known(), !gpu);
    FoliagePass::CountReadback current;
    pass.observe_counts(current);
    rebuild(1);
    const auto before = capped.consume(), after = current.consume();
    if (!before.has_value() || !after.has_value())
        FAIL() << "missing count after reload";
    EXPECT_EQ(before->gpu, gpu);
    EXPECT_EQ(after->gpu, gpu);
    EXPECT_EQ(before->instances, FoliagePass::kMaxInstances);
    EXPECT_LT(after->instances, before->instances);
    EXPECT_EQ(after->instances, pass.instances().size());
    const std::array<std::uint64_t, 4> counts{before->instances,
                                              after->instances,
                                              pass.build_generation(),
                                              pass.frame_instance_count_generation()};
    scene.capture.plane(
        path + "_counts", 4, 1, "U64", sizeof(counts), std::as_bytes(std::span(counts)));
    ASSERT_NO_FATAL_FAILURE(scene.frame(pass, path + "_reload", true));
    ASSERT_NO_FATAL_FAILURE(scene.records(pass, path + "_reload", gpu));
    pass.set_enabled(false);
    scene.frame(pass, path + "_off");
    pass.set_enabled(true);
    scene.ctx.frozen_replay = true;
    scene.frame(pass, path + "_replay");
    EXPECT_EQ(pass.last_draw_calls(), 0u);
    scene.ctx.frozen_replay = false;
    if (!gpu)
        return;

    ASSERT_TRUE(pass.begin_qualification());
    glFinish();
    rebuild(1);
    ASSERT_TRUE(pass.qualification_rebuild_complete());
    for (unsigned phase : {1u, 2u}) {
        if (phase == 2) {
            pass.set_wind({6, 0});
            rebuild(phase);
            rebuild(phase);
        }
        ASSERT_EQ(pass.instance_generation(), pass.build_generation());
        const std::string label = phase == 1 ? "calm" : "wind";
        for (unsigned i = 0; i < 32; ++i) {
            pass.set_evidence_frame(++frame, phase);
            pass.execute(scene.ctx, scene.camera, {.cull_enabled = 1});
            ASSERT_EQ(pass.last_draw_calls(), 1u);
        }
        // A busy feedback binding must leave the ordinary indirect draw live.
        BladeProbe::occupied = true;
        const auto commands = BladeProbe::commands;
        pass.set_evidence_frame(++frame, phase);
        scene.frame(pass, label + "_busy");
        EXPECT_EQ(BladeProbe::commands, commands + 1);
        EXPECT_EQ(pass.vertex_submission_frame(phase), 0u);
        BladeProbe::occupied = false;
        pass.set_evidence_frame(++frame, phase);
        ASSERT_NO_FATAL_FAILURE(scene.frame(pass, label + "_capture"));
        ASSERT_EQ(pass.vertex_submission_frame(phase), frame);
        EXPECT_EQ(BladeProbe::next, pass.instances().size());
        EXPECT_EQ(BladeProbe::samples, phase);
        EXPECT_EQ(state(GL_TRANSFORM_FEEDBACK_BINDING), 0);
        EXPECT_EQ(state(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING), 0);
        glFinish();
        rebuild(phase);
        ASSERT_NO_FATAL_FAILURE(check_feedback(scene, pass, phase, label));
    }
}

TEST(RhiMigration, BladeOrderAndFeedback) {
    luminumbra_shieldrt::HiddenGlContext context("foliage-draw");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    BladeProbe probe;
    ComputeTest::DispatchTrace trace;
    BladeScene scene(capture);
    ASSERT_NO_FATAL_FAILURE(run_path(scene, false));
    EXPECT_TRUE(trace.visibility.empty());
    ASSERT_NO_FATAL_FAILURE(run_path(scene, true));
    ASSERT_EQ(trace.visibility.size(), 4u * 5);
    for (std::size_t i = 0; i < trace.visibility.size(); ++i) {
        GLbitfield expected = GL_SHADER_STORAGE_BARRIER_BIT;
        if (i % 5 == 4)
            expected |= GL_BUFFER_UPDATE_BARRIER_BIT | GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT |
                        GL_COMMAND_BARRIER_BIT;
        EXPECT_EQ(trace.visibility[i], expected) << i;
    }
    capture.plane("barriers",
                  5,
                  4,
                  "U32",
                  5 * sizeof(GLbitfield),
                  std::as_bytes(std::span(trace.visibility)));
    capture.finish(BladeProbe::draws,
                   static_cast<unsigned>(trace.visibility.size()),
                   "count/prefix3/emit/draw/feedback/greater/write/cull/no-blend/vao0/indirect0",
                   glGetError());
}

TEST(FoliageDraw, RejectsStaleCommandsAndMissingTransitionsBeforeBinding) {
    luminumbra_shieldrt::HiddenGlContext context("foliage-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    BladeProbe probe;
    BladeScene scene(capture);
    scene.resize(1);
    auto& encoder = Rhi::current_device().graphics();
    Rhi::FoliageBuffers buffers;
    buffers.init();
    FoliagePass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.shader()->IsValid());
    const glm::mat4 identity(1);
    Rhi::FoliageDraw draw{.resources = scene.registry,
                          .inputs = Rhi::foliage_inputs(scene.ctx, scene.registry),
                          .extent = {scene.width, scene.height},
                          .program = pass.shader()->handle(),
                          .geometry = buffers.handle(),
                          .view = identity,
                          .projection = identity,
                          .camera = scene.camera.Position,
                          .time = 1,
                          .sway_amplitude = .25f,
                          .sway_speed = 1.6f,
                          .fade_start = 48,
                          .fade_end = 92,
                          .cull_enabled = true,
                          .instance_limit = 1};
    glEnable(GL_CULL_FACE);
    const auto refuse = [&](const Rhi::FoliageDraw& invalid) {
        glUseProgram(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindVertexArray(scene.vao);
        glDisable(GL_DEPTH_TEST);
        const auto draws = BladeProbe::draws;
        EXPECT_EQ(encoder.draw_foliage(invalid).draws, 0u);
        EXPECT_EQ(BladeProbe::draws, draws);
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_CURRENT_PROGRAM), 0);
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), static_cast<GLint>(scene.vao));
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    refuse(draw); // No upload.
    const std::array<Blade, 1> blade{};
    ASSERT_EQ(buffers.upload(blade), 1u);
    ASSERT_EQ(encoder.draw_foliage(draw).draws, 1u);
    Shader other(LUMINUMBRA_SOURCE_ROOT "/res/shaders/plant_procgen.vert",
                 LUMINUMBRA_SOURCE_ROOT "/res/shaders/plant_procgen.frag");
    ASSERT_TRUE(other.IsValid());
    draw.program = other.handle();
    refuse(draw);
    draw.program = pass.shader()->handle();
    ++draw.instance_limit;
    refuse(draw);
    --draw.instance_limit;
    ASSERT_TRUE(pass.shader()->Reload());
    refuse(draw);
    draw.program = pass.shader()->handle();
    buffers.init();
    ASSERT_EQ(buffers.upload(blade), 1u);
    refuse(draw);
    draw.geometry = buffers.handle();
    scene.resize(1);
    refuse(draw);
    draw.inputs.scene = scene.registry.lit_scene();
    ++draw.extent.width;
    refuse(draw);
    --draw.extent.width;

    // Even when the union of barrier bits looks right, a copy transition
    // belonging to one store must never authorize the other.
    using Rhi::Access;
    using Rhi::BufferUsage;
    using Rhi::NextUse;
    auto writer = CreateCachedComputeProgram(R"(#version 450 core
layout(local_size_x=1) in;
layout(std430,binding=2) buffer Blades { uint data[]; };
layout(std430,binding=3) buffer Command { uint args[]; };
void main() {
    for (int i=0; i<10; ++i) data[i]=0u;
    args[0]=1u; args[1]=12u; args[2]=1u; args[3]=0u; args[4]=0u;
})");
    ASSERT_TRUE(writer.program);
    const auto program = writer.program.handle();
    ASSERT_TRUE(Rhi::prepare_compute(
        program,
        {.buffers = {{2, Access::Write, sizeof(Blade)}, {3, Access::Write, 5 * sizeof(GLuint)}}}));
    Rhi::StorageBuffer blades, command;
    ASSERT_TRUE(
        blades.allocate(FoliagePass::kMaxInstances * sizeof(Blade), "blades", BufferUsage::Vertex));
    ASSERT_TRUE(command.allocate(5 * sizeof(GLuint), "command", BufferUsage::Indirect));
    draw.instance_limit = FoliagePass::kMaxInstances;
    draw.indirect = Rhi::FoliageIndirect{blades.handle(), command.handle(), sizeof(GLuint)};
    refuse(draw);
    Rhi::BufferView views[]{{blades.handle(), NextUse::Storage | NextUse::Vertex},
                            {command.handle(), NextUse::Indirect | NextUse::CopySource}};
    const Rhi::ComputeDispatch dispatch{.program = program, .x = 1, .buffers = views};
    ASSERT_TRUE(encoder.dispatch(dispatch));
    refuse(draw);
    views[0].after = views[0].after | NextUse::CopySource;
    views[1].after = NextUse::Indirect;
    ASSERT_TRUE(encoder.dispatch(dispatch));
    refuse(draw);
    views[1].after = NextUse::Indirect | NextUse::CopySource;
    ASSERT_TRUE(encoder.dispatch(dispatch));
    ASSERT_EQ(encoder.draw_foliage(draw).draws, 1u);
    auto invalid = draw;
    invalid.indirect = Rhi::FoliageIndirect{blades.handle(), command.handle(), 0};
    refuse(invalid);
    Rhi::AsyncReadbackRing ring;
    invalid.indirect = draw.indirect;
    invalid.feedback.emplace(ring, 1u, 1u, 64u);
    refuse(invalid);
    command.clear();
    refuse(draw);
    ASSERT_TRUE(encoder.dispatch(dispatch));
    command.reset();
    refuse(draw);
}

struct BladeMarkers {
    std::vector<std::string> order;
    std::vector<std::size_t> active;
    Rhi::GroupTiming saved = Rhi::group_timing();
    BladeMarkers() {
        Rhi::group_timing() = {this,
                               [](void* owner, std::string_view name) {
                                   auto& trace = *static_cast<BladeMarkers*>(owner);
                                   trace.order.emplace_back(name);
                                   trace.active.push_back(trace.order.size());
                                   return trace.order.size();
                               },
                               [](void* owner, std::size_t id) {
                                   auto& stack = static_cast<BladeMarkers*>(owner)->active;
                                   ASSERT_FALSE(stack.empty());
                                   EXPECT_EQ(stack.back(), id);
                                   stack.pop_back();
                               }};
    }
    ~BladeMarkers() {
        Rhi::group_timing() = saved;
    }
};

TEST(FoliageDraw, UnsupportedFeedbackKeepsIndirectRenderingLive) {
    luminumbra_shieldrt::HiddenGlContext context("foliage-no-feedback");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    BladeProbe probe;
    BladeScene scene(capture);
    scene.resize(1);
    FoliageTest::ScopedPass owner;
    auto& pass = owner.pass();
    const auto link = std::exchange(glTransformFeedbackVaryings, nullptr);
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    glTransformFeedbackVaryings = link;
    ASSERT_TRUE(pass.shader()->IsValid());
    pass.init_buffers();
    pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.gpu_scatter_active());
    ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                      "data/common/foliage/scatter_set.json"));
    pass.set_evidence_enabled(true);
    FoliagePass::ChunkScatter chunk;
    chunk.density = 1;
    chunk.biome_id = 1;
    BladeMarkers markers;
    for (unsigned i = 1; i <= 3; ++i) {
        pass.set_evidence_frame(i, 1);
        pass.rebuild_instances(
            {chunk},
            +[](void*, float, float) { return FoliagePass::SurfaceSample{10, 0, 1, true}; },
            nullptr,
            scene.camera.Position);
        if (i == 2) {
            ASSERT_TRUE(pass.begin_qualification());
        }
        glFinish();
    }
    ASSERT_TRUE(pass.qualification_rebuild_complete());
    for (unsigned i = 4; i < 36; ++i) {
        pass.set_evidence_frame(i, 1);
        pass.execute(scene.ctx, scene.camera);
    }
    pass.set_evidence_frame(36, 1);
    // The pipeline captures a quad for later fullscreen draws. The foliage
    // context carries just the lighting target and must leave that quad live.
    scene.ctx.registry = &scene.registry;
    scene.ctx.fullscreen.quad = RenderProbe::Quad(scene.ctx, scene.vao);
    const auto quad = scene.ctx.fullscreen_inputs().quad;
    ASSERT_TRUE(scene.registry.valid(quad));
    scene.ctx.fullscreen.quad = {};
    scene.frame(pass, "unsupported");
    EXPECT_TRUE(scene.registry.valid(quad));
    EXPECT_EQ(pass.vertex_submission_frame(1), 0u);
    EXPECT_EQ(BladeProbe::samples, 0u);
    EXPECT_EQ(BladeProbe::commands, 33u);
    EXPECT_TRUE(markers.active.empty());
    std::vector<std::string> expected;
    for (unsigned i = 0; i < 2; ++i)
        expected.insert(expected.end(),
                        {"foliage", "foliage_count", "foliage_prefix", "foliage_emit"});
    expected.insert(expected.end(), 33, "foliage_draw");
    EXPECT_EQ(markers.order, expected);
}
} // namespace
