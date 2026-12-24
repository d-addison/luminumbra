#include "../performance/shieldrt_gl_harness.h"
#include "TerrainCullingTestPeer.h"
#include "pass_resource_probe.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/GBufferTargets.h"
#include "rendering/Shader.h"
#include "rendering/rhi/Replay.h"
#include "rhi_migration_capture.h"
#include "rhi_program_probe.h"

#include <algorithm>
#include <array>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;
using Peer = TerrainCullingTestPeer;

constexpr unsigned width = 64, height = 16;
constexpr glm::vec4 planes[6]{};
using Command = std::array<u32, 5>;
using Commands = std::array<Command, 4>;
using Origins = std::array<glm::vec4, 4>;

GLuint binding(GLenum name) {
    GLint value = 0;
    glGetIntegerv(name, &value);
    return static_cast<GLuint>(value);
}

// Observe the actual dispatches and the two stores selected by each VAO.
// Hiding a completion is deterministic even if readback finished the GPU work.
struct Trace {
    static inline PFNGLDRAWELEMENTSINDIRECTPROC single;
    static inline PFNGLMULTIDRAWELEMENTSINDIRECTPROC multi;
    static inline PFNGLBUFFERDATAPROC allocate;
    static inline PFNGLBUFFERSUBDATAPROC upload;
    static inline PFNGLCLIENTWAITSYNCPROC wait;
    static inline PFNGLFENCESYNCPROC insert;
    static inline PFNGLDELETESYNCPROC release;
    static inline std::array<GLuint, 2> arrays, buffers;
    static inline std::array<u32, 2> calls, commands, stores;
    static inline unsigned created, deleted, polls, writes;
    static inline bool busy;

    static void observe(const void* offset, unsigned count) {
        const auto vao = binding(GL_VERTEX_ARRAY_BINDING);
        const unsigned first = commands[0] + commands[1];
        const unsigned bucket = first / 2;
        ASSERT_LT(bucket, arrays.size());
        EXPECT_EQ(vao, arrays[bucket]);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(offset), first * sizeof(Command));
        ++calls[bucket];
        commands[bucket] += count;
        GLint origin = 0;
        glGetVertexArrayIndexediv(vao, 1, GL_VERTEX_BINDING_BUFFER, &origin);
        const std::array actual{binding(GL_DRAW_INDIRECT_BUFFER_BINDING),
                                static_cast<GLuint>(origin)};
        if (!first)
            buffers = actual;
        EXPECT_EQ(buffers, actual);
    }
    static void APIENTRY draw(GLenum mode, GLenum type, const void* offset) {
        observe(offset, 1);
        single(mode, type, offset);
    }
    static void APIENTRY
    batch(GLenum mode, GLenum type, const void* offset, GLsizei n, GLsizei stride) {
        EXPECT_EQ(stride, sizeof(Command));
        EXPECT_EQ(n, 2);
        observe(offset, static_cast<unsigned>(n));
        multi(mode, type, offset, n, stride);
    }
    static void APIENTRY store(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
        EXPECT_EQ(data, nullptr);
        ++stores[target == GL_DRAW_INDIRECT_BUFFER ? 0u : 1u];
        allocate(target, size, data, usage);
    }
    static void APIENTRY write(GLenum target, GLintptr offset, GLsizeiptr size, const void* data) {
        if (busy) {
            EXPECT_EQ(stores[0], 1u);
            EXPECT_EQ(stores[1], 1u);
        }
        ++writes;
        upload(target, offset, size, data);
    }
    static GLenum APIENTRY poll(GLsync sync, GLbitfield flags, GLuint64 timeout) {
        EXPECT_EQ(timeout, 0u);
        ++polls;
        if (busy) {
            EXPECT_EQ(flags, 0u);
            return GL_TIMEOUT_EXPIRED;
        }
        return wait(sync, flags, timeout);
    }
    static GLsync APIENTRY fence(GLenum condition, GLbitfield flags) {
        ++created;
        return insert(condition, flags);
    }
    static void APIENTRY erase(GLsync sync) {
        ++deleted;
        release(sync);
    }
    static void reset() {
        calls = commands = stores = {};
        writes = 0;
    }
    explicit Trace(const ChunkGeometryPool& pool) {
        arrays = {Rhi::Gl::Resources::terrain_names(pool, pool.blocks()[0].geometry).vao,
                  Rhi::Gl::Resources::terrain_names(pool, pool.blocks()[1].geometry).vao};
        busy = false;
        created = deleted = polls = 0;
        reset();
        single = std::exchange(glDrawElementsIndirect, draw);
        multi = std::exchange(glMultiDrawElementsIndirect, batch);
        allocate = std::exchange(glBufferData, store);
        upload = std::exchange(glBufferSubData, write);
        wait = std::exchange(glClientWaitSync, poll);
        insert = std::exchange(glFenceSync, fence);
        release = std::exchange(glDeleteSync, erase);
    }
    ~Trace() {
        glDrawElementsIndirect = single;
        glMultiDrawElementsIndirect = multi;
        glBufferData = allocate;
        glBufferSubData = upload;
        glClientWaitSync = wait;
        glFenceSync = insert;
        glDeleteSync = release;
    }
};

struct Pixels {
    std::array<std::uint16_t, width * height * 3> position{};
    std::array<std::uint8_t, width * height * 4> normal{}, albedo{};
    std::array<std::uint16_t, width * height * 2> material{}, motion{};
    std::array<float, width * height> depth{};
    bool operator==(const Pixels&) const = default;
};

struct Scene {
    RenderPipeline& pipeline;
    MigrationCapture& capture;
    SubmitTerrainChunksFn submit;
    Commands expected;
    Origins origins;
    GBuffer target;
    unsigned draws = 0;

    void
    render(const std::string& label, Shader& shader, bool separate, bool clipped, Pixels& pixels) {
        shader.use();
        glm::mat4 view(1), projection(1);
        view[3].x = -32;
        projection[0].x = 1.f / 32;
        projection[1].y = 1.f / 8;
        shader.setMat4("view", view);
        shader.setMat4("projection", projection);
        shader.setMat3("u_normalViewMatrix", glm::mat3(1));
        shader.setMat4("u_prev_view_proj", glm::mat4(1));
        shader.setVec2("u_inv_screen_size", 1.f / width, 1.f / height);
        shader.setInt("u_useInstanceOrigin", 1);
        shader.setInt("u_forceFlat", 1);
        shader.setInt("u_materialLUT", 0);
        shader.setInt("u_terrainTextures", 1);
        shader.setInt("u_terrainNormals", 2);
        shader.setInt("u_terrainRoughness", 3);
        shader.setInt("u_skinnedTextures", 4);
        shader.setFloat("u_farClipFarRadius", clipped ? 27.f : 0.f);
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(target));
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        Trace::reset();
        const auto stats = submit(planes);
        EXPECT_EQ(stats.visible_chunks, 4u);
        EXPECT_EQ(stats.draws, 4u);
        EXPECT_EQ(stats.indices, 12u);
        EXPECT_EQ(Trace::writes, 2u);
        for (unsigned b = 0; b < 2; ++b) {
            EXPECT_EQ(Trace::calls[b], separate ? 2u : 1u);
            EXPECT_EQ(Trace::commands[b], 2u);
            draws += Trace::calls[b];
            EXPECT_TRUE(Peer::TerrainPool(pipeline).blocks()[b].submitted);
        }
        EXPECT_EQ(binding(GL_VERTEX_ARRAY_BINDING), 0u);
        EXPECT_EQ(binding(GL_ARRAY_BUFFER_BINDING), 0u);
        EXPECT_EQ(binding(GL_DRAW_INDIRECT_BUFFER_BINDING), 0u);
        EXPECT_EQ(binding(GL_CURRENT_PROGRAM), RenderProbe::Program(shader.handle()));
        EXPECT_EQ(binding(GL_DRAW_FRAMEBUFFER_BINDING), RenderProbe::Framebuffer(target));
        EXPECT_EQ(binding(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_TRUE(glIsEnabled(GL_CLIP_DISTANCE0));
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        EXPECT_FALSE(glIsEnabled(GL_BLEND));

        Commands gpu_commands{};
        Origins gpu_origins{};
        glGetNamedBufferSubData(Trace::buffers[0], 0, sizeof(gpu_commands), gpu_commands.data());
        glGetNamedBufferSubData(Trace::buffers[1], 0, sizeof(gpu_origins), gpu_origins.data());
        EXPECT_EQ(gpu_commands, expected);
        EXPECT_EQ(gpu_origins, origins);
        const auto record = [&](const char* suffix, const char* format, const auto& data) {
            const auto bytes = std::as_bytes(std::span(data));
            capture.plane(
                label + suffix, static_cast<unsigned>(data.size()), 1, format, bytes.size(), bytes);
        };
        EXPECT_TRUE(std::ranges::equal(std::as_bytes(std::span(gpu_commands)),
                                       pipeline.terrain_command_bytes()));
        EXPECT_TRUE(std::ranges::equal(gpu_origins, pipeline.terrain_origins()));
        record("_commands", "DrawElementsIndirect", gpu_commands);
        record("_origins", "RGBA32F", gpu_origins);
        record("_calls", "U32", Trace::calls);
        record("_counts", "U32", Trace::commands);
        const auto read = [&](const char* suffix,
                              const char* name,
                              GLenum attachment,
                              GLenum format,
                              GLenum type,
                              auto& data) {
            if (attachment)
                glReadBuffer(attachment);
            glReadPixels(0, 0, width, height, format, type, data.data());
            capture.plane(label + suffix,
                          width,
                          height,
                          name,
                          sizeof(data) / height,
                          std::as_bytes(std::span(data)));
        };
        read("_position", "RGB16F", GL_COLOR_ATTACHMENT0, GL_RGB, GL_HALF_FLOAT, pixels.position);
        read("_normal", "RGBA8", GL_COLOR_ATTACHMENT1, GL_RGBA, GL_UNSIGNED_BYTE, pixels.normal);
        read("_albedo", "RGBA8", GL_COLOR_ATTACHMENT2, GL_RGBA, GL_UNSIGNED_BYTE, pixels.albedo);
        read("_material", "RG16F", GL_COLOR_ATTACHMENT3, GL_RG, GL_HALF_FLOAT, pixels.material);
        read("_motion", "RG16F", GL_COLOR_ATTACHMENT4, GL_RG, GL_HALF_FLOAT, pixels.motion);
        read("_depth", "D32F", 0, GL_DEPTH_COMPONENT, GL_FLOAT, pixels.depth);
        std::array<DiagnosticId, width * height> ids{};
        if (separate)
            read("_ids", "RGBA32UI", GL_COLOR_ATTACHMENT6, GL_RGBA_INTEGER, GL_UNSIGNED_INT, ids);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        for (unsigned i = 0; i < 4; ++i) {
            const auto center = 5 * width + i * 16 + 8;
            EXPECT_EQ(pixels.normal[4 * center + 3], 11 + i);
            EXPECT_NE(pixels.material[2 * center], 0);
            EXPECT_NE(pixels.albedo[4 * center], 0);
            EXPECT_NE(pixels.motion[2 * center], 0);
            EXPECT_EQ(pixels.depth[center], static_cast<float>(i + 1) / 8);
            if (separate) {
                EXPECT_EQ(ids[center][0], i + 1);
            }
        }
        EXPECT_GT(std::ranges::count(pixels.depth, 0.f), 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
};

void check_frozen_replay_before_upload(RenderPipeline& pipeline,
                                       const SubmitTerrainChunksFn& submit) {
    Peer::TerrainMode(pipeline, false, true);
    EXPECT_THROW(submit(planes), std::logic_error); // A frozen replay cannot grow storage.
    EXPECT_EQ(Trace::writes, 0u);
    EXPECT_EQ(Trace::created, 0u);
    Peer::TerrainMode(pipeline, false);
}

TEST(RhiMigration, BucketBaseAndOrigin) {
    luminumbra_shieldrt::HiddenGlContext context("terrain-buckets");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    auto pipeline = std::make_unique<RenderPipeline>();
    auto& pool = Peer::TerrainPool(*pipeline);
    const std::array<VoxelVertex, 3> triangle{{
        {{1, -6, 0}, {0, 0, 1}, 0},
        {{15, -6, 0}, {0, 0, 1}, 0},
        {{8, 6, 0}, {0, 0, 1}, 0},
    }};
    constexpr std::array indices{0u, 1u, 2u};
    // Leave two aligned index slots in block zero. Both blocks begin with
    // degenerate indices so a missing index offset cannot draw this triangle.
    const std::vector<u32> padding((1u << 21) - 128u, 0u);
    std::array<u32, 4> handles{};
    Commands expected{};
    Origins origins{};
    for (unsigned i = 0; i < handles.size(); ++i) {
        if (i % 2 == 0) {
            const auto count = i == 0 ? static_cast<u32>(padding.size()) : 64u;
            ASSERT_NE(pool.allocate(triangle.data(), 3, padding.data(), count, "pad"),
                      pool.kInvalid);
        }
        auto vertices = triangle;
        for (auto& vertex : vertices) {
            vertex.position.z = static_cast<float>(i + 1) / 8;
            vertex.material_id = 11 + i;
        }
        handles[i] = pool.allocate(vertices.data(), 3, indices.data(), 3, "triangle");
        ASSERT_NE(handles[i], pool.kInvalid);
        const auto& slice = pool.allocation(handles[i]);
        ASSERT_EQ(slice.block_index, i / 2);
        ASSERT_GT(slice.index_offset, 0u);
        ASSERT_GT(slice.vertex_offset, 0u);
        expected[i] = {3, 1, slice.index_offset, slice.vertex_offset, i};
        origins[i] = {static_cast<float>(i * 16), 0, 0, 0};
    }
    auto submit = Peer::TerrainSubmitter(*pipeline, handles);
    RenderResourceRegistry registry;
    Scene scene{*pipeline, capture, submit, expected, origins, {}};
    CreateGBufferTargets(scene.target, registry, width, height);
    ASSERT_NE(RenderProbe::Framebuffer(scene.target), 0u);
    glViewport(0, 0, width, height);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glClearDepth(0);
    glEnable(GL_CLIP_DISTANCE0);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    constexpr std::array material{.25f, .5f, .75f, 0.f};
    GLuint lut = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &lut);
    glTextureStorage2D(lut, 1, GL_RGBA32F, 1, 1);
    glClearTexImage(lut, 0, GL_RGBA, GL_FLOAT, material.data());
    glBindTextureUnit(0, lut);
    constexpr auto vert = LUMINUMBRA_SOURCE_ROOT "/res/shaders/g_buffer.vert";
    constexpr auto frag = LUMINUMBRA_SOURCE_ROOT "/res/shaders/g_buffer.frag";
    Shader legacy(vert, frag);
    Shader ladder(vert, frag, {}, {"LUMINUMBRA_FAR_WORLD_LADDER 1"});
    ASSERT_TRUE(legacy.IsValid()) << legacy.Diagnostic();
    ASSERT_TRUE(ladder.IsValid()) << ladder.Diagnostic();
    DiagnosticTargets targets;
    Trace trace(pool);
    check_frozen_replay_before_upload(*pipeline, submit);
    Pixels full{};
    scene.render("unclipped", legacy, false, false, full);
    const auto first = Trace::buffers;
    for (const bool use_ladder : {false, true}) {
        Peer::TerrainMode(*pipeline, use_ladder);
        auto& shader = use_ladder ? ladder : legacy;
        const std::string label = use_ladder ? "ladder" : "legacy";
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture diagnostic(targets, table);
        // The same active scope without a deferred attachment must stay batched.
        Pixels batched{}, separate{};
        scene.render(label + "_multi", shader, false, true, batched);
        EXPECT_GT(std::ranges::count(batched.depth, 0.f), std::ranges::count(full.depth, 0.f));
        EXPECT_EQ(table.resolve(1), nullptr);
        ASSERT_TRUE(diagnostic.attach(scene.target, {width, height}));
        auto* variant = diagnostic.variant(&shader, use_ladder);
        ASSERT_NE(variant, nullptr);
        ASSERT_NE(variant, &shader);
        scene.render(label + "_single", *variant, true, true, separate);
        EXPECT_TRUE(batched == separate);
        diagnostic.detach();
        EXPECT_TRUE(diagnostic.complete());
        EXPECT_NE(table.resolve(4), nullptr);
        EXPECT_EQ(table.resolve(5), nullptr);
        legacy.use();
    }

    // Fill the other slots before wrapping. Busy and signalled pairs must
    // take different storage paths, even after a replay has used the GPU.
    constexpr auto slots = TerrainStreamRing::kSlotCount;
    ASSERT_EQ(Trace::created, 5u);
    Peer::TerrainMode(*pipeline, false);
    for (std::size_t i = 5; i < slots; ++i) {
        Trace::reset();
        ASSERT_EQ(submit(planes).draws, 4u);
        scene.draws += Trace::calls[0] + Trace::calls[1];
    }
    ASSERT_EQ(Trace::polls, 0u);
    const auto prior_origin = Trace::buffers[1];
    ASSERT_NE(prior_origin, first[1]);
    const auto& stats = pipeline->terrain_stream_diagnostics();
    EXPECT_EQ(stats.submissions, slots);
    Trace::busy = true;
    Peer::TerrainMode(*pipeline, false, true);
    Pixels replay{};
    {
        auto access = Rhi::make_replay_state();
        ReplayStateGuard guard(*access);
        scene.render("replay", legacy, false, false, replay);
    }
    EXPECT_TRUE(full == replay);
    EXPECT_EQ(first, Trace::buffers);
    for (const auto vao : Trace::arrays) {
        GLint restored = 0;
        glGetVertexArrayIndexediv(vao, 1, GL_VERTEX_BINDING_BUFFER, &restored);
        EXPECT_EQ(static_cast<GLuint>(restored), prior_origin);
    }
    EXPECT_EQ(Trace::polls, 1u);
    EXPECT_EQ(Trace::deleted, 1u);
    EXPECT_EQ(stats.submissions, slots);
    EXPECT_EQ(stats.orphanings, 0u);
    Peer::TerrainMode(*pipeline, false);
    Trace::reset();
    ASSERT_EQ(submit(planes).draws, 4u);
    scene.draws += Trace::calls[0] + Trace::calls[1];
    EXPECT_EQ(stats.orphanings, 1u);
    EXPECT_EQ(stats.same_frame_slot_reuses, 1u);
    Trace::busy = false;
    glFinish();
    Trace::reset();
    ASSERT_EQ(submit(planes).draws, 4u);
    scene.draws += Trace::calls[0] + Trace::calls[1];
    EXPECT_EQ(Trace::polls, 3u);
    EXPECT_EQ(Trace::stores[0] + Trace::stores[1], 0u);
    EXPECT_EQ(stats.orphanings, 1u);
    EXPECT_EQ(stats.submissions, slots + 2);
    pool.free(handles[1]);
    pool.free(handles[3]);
    EXPECT_EQ(pool.retired_count(), 2u);
    glFinish();
    pool.reclaim();
    EXPECT_EQ(pool.retired_count(), 0u);
    EXPECT_EQ(Trace::created, slots + 5);
    glUseProgram(0);
    glDeleteTextures(1, &lut);
    DestroyGBufferTargets(scene.target, registry);
    pipeline->shutdown();
    EXPECT_EQ(Trace::created, Trace::deleted);
    EXPECT_FALSE(glIsBuffer(first[0]));
    EXPECT_FALSE(glIsBuffer(first[1]));
    const std::array retirement{Trace::created, Trace::deleted, Trace::polls};
    capture.plane(
        "retirement", 3, 1, "U32", sizeof(retirement), std::as_bytes(std::span(retirement)));
    capture.finish(scene.draws,
                   0,
                   "terrain/greater/clipped/no-cull/no-blend/vao0/indirect0/retired",
                   glGetError());
}

// A bad final command must not submit the earlier commands, advance the cursor,
// or even bind scratch storage. Recycle a live slot at identical offsets.
TEST(RhiMigration, TerrainRejectsStaleBucketBeforeUpload) {
    luminumbra_shieldrt::HiddenGlContext context("terrain-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    ChunkGeometryPool pool;
    const std::array<VoxelVertex, 3> vertices{};
    constexpr std::array indices{0u, 1u, 2u};
    const auto first = pool.allocate(vertices.data(), 3, indices.data(), 3, nullptr);
    const auto second = pool.allocate(vertices.data(), 3, indices.data(), 3, nullptr);
    ASSERT_NE(first, ChunkGeometryPool::kInvalid);
    ASSERT_NE(second, ChunkGeometryPool::kInvalid);
    std::array residents{pool.allocation_handle(first), pool.allocation_handle(second)};
    const auto slice = pool.allocation(second);
    std::array commands{
        Rhi::TerrainStream::Command{3, 1, 0, 0, 0},
        Rhi::TerrainStream::Command{3, 1, slice.index_offset, slice.vertex_offset, 1}};
    const std::array<glm::vec4, 2> origins{};
    std::array<std::size_t, 1> counts{2};
    Rhi::TerrainStream stream;
    Rhi::TerrainStream::Submission batch{commands, origins, residents, counts};
    const auto& block = pool.blocks()[0];
    const auto objects = Rhi::Gl::Resources::terrain_names(pool, block.geometry);
    glBindVertexArray(objects.vao);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, objects.ebo);
    const auto reject = [&] {
        EXPECT_THROW(stream.submit(pool, batch), std::invalid_argument);
        EXPECT_EQ(stream.cursor(), 0u);
        EXPECT_EQ(stream.buffer_count(), 0u);
        EXPECT_EQ(stream.diagnostics().submissions, 0u);
        EXPECT_FALSE(block.submitted);
        EXPECT_EQ(binding(GL_VERTEX_ARRAY_BINDING), objects.vao);
        EXPECT_EQ(binding(GL_DRAW_INDIRECT_BUFFER_BINDING), objects.ebo);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    counts[0] = 3;
    reject();
    counts[0] = 2;
    batch.origins = std::span(origins).first(1);
    reject();
    batch.origins = origins;
    const auto valid = commands[1];
    commands[1].baseVertex = 0;
    reject();
    commands[1] = valid;
    pool.free(second);
    ASSERT_EQ(pool.allocate(vertices.data(), 3, indices.data(), 3, nullptr), second);
    ASSERT_EQ(pool.allocation(second).index_offset, slice.index_offset);
    ASSERT_NE(pool.allocation(second).geometry_generation, residents[1].generation);
    reject();
    glBindVertexArray(0);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
}
} // namespace
