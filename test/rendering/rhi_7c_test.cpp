#include "../performance/shieldrt_gl_harness.h"
#include "rendering/passes/ChunkGeometryPool.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;
using Pool = ChunkGeometryPool;

constexpr unsigned width = 24, height = 16;
const std::array<VoxelVertex, 4> vertices{{
    {{-.875f, -.75f, .5f}, {0, 0, 1}, 11},
    {{-.125f, -.75f, .5f}, {0, 0, 1}, 12},
    {{-.125f, .75f, .5f}, {0, 0, 1}, 13},
    {{-.875f, .75f, .5f}, {0, 0, 1}, 14},
}};
constexpr std::array before{0u, 1u, 2u};
constexpr std::array after{0u, 2u, 3u};

template<class T>
std::vector<T> read_range(GLuint buffer, u32 offset, u32 count) {
    std::vector<T> result(count);
    glGetNamedBufferSubData(buffer,
                            static_cast<GLintptr>(offset * sizeof(T)),
                            static_cast<GLsizeiptr>(count * sizeof(T)),
                            result.data());
    return result;
}

void check_slice(const Pool& pool,
                 const Pool::Allocation& a,
                 std::span<const VoxelVertex> expected_vertices,
                 std::span<const u32> expected_indices,
                 MigrationCapture* capture = nullptr,
                 const std::string& label = {}) {
    const auto block =
        Rhi::Gl::Resources::terrain_names(pool, pool.blocks().at(a.block_index).geometry);
    const auto v = read_range<VoxelVertex>(block.vbo, a.vertex_offset, a.vertex_count);
    const auto i = read_range<u32>(block.ebo, a.index_offset, a.index_count);
    const auto bytes = std::as_bytes(std::span(v));
    EXPECT_TRUE(std::ranges::equal(bytes, std::as_bytes(expected_vertices)));
    EXPECT_TRUE(std::ranges::equal(i, expected_indices));
    if (capture) {
        capture->plane(label + "_vertices", a.vertex_count, 1, "VoxelVertex", bytes.size(), bytes);
        capture->plane(label + "_indices",
                       a.index_count,
                       1,
                       "U32",
                       i.size() * sizeof(u32),
                       std::as_bytes(std::span(i)));
    }
}

// Fail the second map after real vertex storage has been mapped. Count deletes
// as well as checking GL liveness, so double retirement fails the test too.
struct MapFailure {
    static inline PFNGLMAPBUFFERRANGEPROC map;
    static inline PFNGLDELETEBUFFERSPROC delete_buffers;
    static inline PFNGLDELETEVERTEXARRAYSPROC delete_arrays;
    static inline GLuint vao, vbo, ebo;
    static inline unsigned arrays, buffers, maps;
    static void* APIENTRY fail(GLenum target, GLintptr offset, GLsizeiptr size, GLbitfield flags) {
        ++maps;
        GLint name = 0;
        if (target == GL_ARRAY_BUFFER) {
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &name);
            vbo = static_cast<GLuint>(name);
            return map(target, offset, size, flags);
        }
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &name);
        vao = static_cast<GLuint>(name);
        glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &name);
        ebo = static_cast<GLuint>(name);
        return nullptr;
    }
    static void APIENTRY release_buffers(GLsizei count, const GLuint* names) {
        buffers += static_cast<unsigned>(count);
        delete_buffers(count, names);
    }
    static void APIENTRY release_arrays(GLsizei count, const GLuint* names) {
        arrays += static_cast<unsigned>(count);
        delete_arrays(count, names);
    }
    MapFailure() {
        maps = arrays = buffers = vao = vbo = ebo = 0;
        map = std::exchange(glMapBufferRange, fail);
        delete_buffers = std::exchange(glDeleteBuffers, release_buffers);
        delete_arrays = std::exchange(glDeleteVertexArrays, release_arrays);
    }
    ~MapFailure() {
        glMapBufferRange = map;
        glDeleteBuffers = delete_buffers;
        glDeleteVertexArrays = delete_arrays;
    }
};

// Never manufacture completion. Only hide a real result until the consumer
// has finished, or refuse to issue a fence at all.
struct Completion {
    static inline PFNGLFENCESYNCPROC fence;
    static inline PFNGLCLIENTWAITSYNCPROC wait;
    static inline PFNGLDELETESYNCPROC release;
    static inline bool missing, busy;
    static inline unsigned created, deleted, polls, denied;
    static GLsync APIENTRY insert(GLenum condition, GLbitfield flags) {
        if (missing) {
            ++denied;
            return nullptr;
        }
        ++created;
        return fence(condition, flags);
    }
    static GLenum APIENTRY poll(GLsync sync, GLbitfield flags, GLuint64 timeout) {
        ++polls;
        EXPECT_EQ(timeout, 0u);
        EXPECT_EQ(flags, static_cast<GLbitfield>(GL_SYNC_FLUSH_COMMANDS_BIT));
        return busy ? GL_TIMEOUT_EXPIRED : wait(sync, flags, timeout);
    }
    static void APIENTRY erase(GLsync sync) {
        ++deleted;
        release(sync);
    }
    Completion() {
        missing = busy = false;
        created = deleted = polls = denied = 0;
        fence = std::exchange(glFenceSync, insert);
        wait = std::exchange(glClientWaitSync, poll);
        release = std::exchange(glDeleteSync, erase);
    }
    ~Completion() {
        glFenceSync = fence;
        glClientWaitSync = wait;
        glDeleteSync = release;
        EXPECT_EQ(created, deleted);
    }
};

void pressure_controls() {
    Completion completion;
    Pool pool;
    // Exhaust the handle budget using small uploads. No synthetic capacity
    // or storage overrides. The only remaining update path is in-place reuse.
    for (u32 index = 0; index < Pool::kMaxAllocations; ++index)
        ASSERT_EQ(pool.allocate(vertices.data(), 4, before.data(), 3, nullptr), index);
    const auto resident = pool.allocation(0);
    const auto original = pool.allocation_handle(0);
    const auto other = static_cast<u32>(Pool::kMaxAllocations - 1);
    const auto last = pool.allocation(other);
    ASSERT_NE(resident.block_index, last.block_index);
    auto changed = vertices;
    changed[0].material_id = 55;
    pool.mark_submitted(resident.block_index);
    completion.busy = true;
    EXPECT_EQ(pool.update(0, changed.data(), 4, after.data(), 3, nullptr), Pool::kInvalid);
    EXPECT_EQ(completion.polls, 1u);
    EXPECT_EQ(pool.allocation(0).geometry_generation, resident.geometry_generation);
    check_slice(pool, resident, vertices, before);
    pool.mark_submitted(resident.block_index);
    EXPECT_EQ(completion.created, 2u);
    EXPECT_EQ(completion.deleted, 1u);
    glFinish();
    completion.busy = false;
    EXPECT_EQ(pool.update(0, changed.data(), 4, after.data(), 3, nullptr), 0u);
    EXPECT_NE(pool.allocation(0).geometry_generation, resident.geometry_generation);
    EXPECT_EQ(pool.resolve(original), nullptr);
    check_slice(pool, pool.allocation(0), changed, after);

    pool.mark_submitted(last.block_index);
    completion.missing = true;
    EXPECT_EQ(pool.update(other, changed.data(), 4, after.data(), 3, nullptr), Pool::kInvalid);
    completion.missing = false;
    EXPECT_EQ(pool.update(other, changed.data(), 4, after.data(), 3, nullptr), Pool::kInvalid);
    EXPECT_EQ(completion.denied, 1u);
    EXPECT_EQ(completion.polls, 2u);
    EXPECT_EQ(pool.allocation(other).geometry_generation, last.geometry_generation);
    check_slice(pool, last, vertices, before);
    pool.destroy();
}

void failed_second_mapping(Pool& pool, u32 first) {
    MapFailure fault;
    EXPECT_EQ(pool.update(first, vertices.data(), 4, after.data(), 3, "fail"), Pool::kInvalid);
    EXPECT_EQ(fault.maps, 2u);
    EXPECT_NE(fault.vbo, fault.ebo);
    EXPECT_NE(fault.vao, 0u);
    EXPECT_EQ(fault.buffers, 2u);
    EXPECT_EQ(fault.arrays, 1u);
    EXPECT_FALSE(glIsVertexArray(fault.vao));
    EXPECT_FALSE(glIsBuffer(fault.vbo));
    EXPECT_FALSE(glIsBuffer(fault.ebo));
}

struct BlockRenderer {
    Pool& pool;
    MigrationCapture& capture;
    GLuint origin_buffer;
    u32 second;
    std::span<const VoxelVertex> right;
    unsigned draws = 0;

    void render(const std::string& label,
                u32 left,
                std::span<const VoxelVertex> data,
                std::span<const u32> indices) {
        check_slice(pool, pool.allocation(left), data, indices, &capture, label + "_left");
        check_slice(pool, pool.allocation(second), right, before, &capture, label + "_right");
        constexpr std::array<GLuint, 4> clear{};
        glClearBufferuiv(GL_COLOR, 0, clear.data());
        glClear(GL_DEPTH_BUFFER_BIT);
        for (const auto handle : {left, second}) {
            ASSERT_TRUE(pool.valid_allocation(handle, 3));
            const auto& a = pool.allocation(handle);
            glBindVertexArray(
                Rhi::Gl::Resources::terrain_names(pool, pool.blocks()[a.block_index].geometry).vao);
            glBindVertexBuffer(1,
                               origin_buffer,
                               static_cast<GLintptr>(a.block_index * 3 * sizeof(float)),
                               3 * sizeof(float));
            const auto offset = static_cast<std::uintptr_t>(a.index_offset) * sizeof(u32);
            glDrawElementsBaseVertex(GL_TRIANGLES,
                                     static_cast<GLsizei>(a.index_count),
                                     GL_UNSIGNED_INT,
                                     reinterpret_cast<const void*>(offset),
                                     static_cast<GLint>(a.vertex_offset));
            ++draws;
            pool.mark_submitted(a.block_index);
        }
        glBindVertexArray(0);
        std::array<u32, width * height> ids{};
        std::array<float, width * height> depth{};
        glReadPixels(0, 0, width, height, GL_RED_INTEGER, GL_UNSIGNED_INT, ids.data());
        glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        EXPECT_GT(std::ranges::count(ids, data[indices.back()].material_id), 0);
        EXPECT_GT(std::ranges::count(ids, 33u), 0);
        EXPECT_GT(std::ranges::count(ids, 0u), 0);
        EXPECT_GT(std::ranges::count(depth, data[0].position.z), 0);
        EXPECT_GT(std::ranges::count(depth, .75f), 0);
        capture.plane(label + "_ids",
                      width,
                      height,
                      "R32UI",
                      width * sizeof(u32),
                      std::as_bytes(std::span(ids)));
        capture.plane(label + "_depth",
                      width,
                      height,
                      "D32F",
                      width * sizeof(float),
                      std::as_bytes(std::span(depth)));
    }
};

TEST(RhiMigration, PoolFenceNoReuse) {
    luminumbra_shieldrt::HiddenGlContext context("terrain-pool");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    const char* vertex = R"(#version 450 core
layout(location=0) in vec3 position;
layout(location=1) in vec3 normal;
layout(location=2) in uint material;
layout(location=3) in vec3 origin;
flat out uint id;
void main() {
    gl_Position = vec4(position.xy + origin.xy, position.z * normal.z, 1);
    id = material;
})";
    const char* fragment = R"(#version 450 core
flat in uint id;
layout(location=0) out uint result;
void main() { result = id; })";
    const auto program = glCreateProgram();
    const auto attach = [program](GLenum stage, const char* source) {
        const auto shader = glCreateShader(stage);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        glAttachShader(program, shader);
        glDeleteShader(shader);
    };
    attach(GL_VERTEX_SHADER, vertex);
    attach(GL_FRAGMENT_SHADER, fragment);
    GLint linked = GL_FALSE;
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    glUseProgram(program);
    GLuint fbo = 0;
    std::array<GLuint, 2> textures{};
    glCreateTextures(GL_TEXTURE_2D, 2, textures.data());
    glTextureStorage2D(textures[0], 1, GL_R32UI, width, height);
    glTextureStorage2D(textures[1], 1, GL_DEPTH_COMPONENT32F, width, height);
    glCreateFramebuffers(1, &fbo);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, textures[0], 0);
    glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, textures[1], 0);
    ASSERT_EQ(glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, width, height);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glClearDepth(0);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);

    pressure_controls();
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    Completion completion;
    Pool pool;
    // Leave one aligned slot at the end of the index store. Both offsets
    // of the left triangle are nonzero. The right triangle forces block 2.
    const std::vector<u32> padding((1u << 21) - 64u, 1u);
    const auto anchor = pool.allocate(
        vertices.data(), 4, padding.data(), static_cast<u32>(padding.size()), "anchor");
    ASSERT_NE(anchor, Pool::kInvalid);
    const auto first = pool.allocate(vertices.data(), 4, before.data(), 3, "left");
    ASSERT_NE(first, Pool::kInvalid);
    const auto old = pool.allocation(first);
    const auto stale = pool.allocation_handle(first);
    ASSERT_EQ(pool.resolve(stale), &pool.allocation(first));
    ASSERT_NE(old.vertex_offset, 0u);
    ASSERT_EQ(old.index_offset, padding.size());
    const auto bytes = pool.storage_bytes();
    failed_second_mapping(pool, first);
    ASSERT_EQ(pool.block_count(), 1u);
    ASSERT_EQ(pool.storage_bytes(), bytes);
    ASSERT_EQ(pool.live_allocation_count(), 2u);
    ASSERT_EQ(pool.allocation(first).geometry_generation, old.geometry_generation);
    auto right = vertices;
    for (auto& v : right) {
        v.position.z = .75f;
        v.material_id += 20;
    }
    const auto second = pool.allocate(right.data(), 4, before.data(), 3, "right");
    ASSERT_NE(second, Pool::kInvalid);
    ASSERT_EQ(pool.block_count(), 2u);
    ASSERT_EQ(pool.allocation(second).block_index, 1u);
    check_slice(pool, pool.allocation(anchor), vertices, padding, &capture, "anchor");

    const std::array<float, 6> origins{0, 0, 0, 1, 0, 0};
    GLuint origin_buffer = 0;
    glCreateBuffers(1, &origin_buffer);
    glNamedBufferStorage(origin_buffer, sizeof(origins), origins.data(), 0);
    BlockRenderer renderer{pool, capture, origin_buffer, second, right};
    renderer.render("before", first, vertices, before);
    auto changed = vertices;
    for (auto& v : changed)
        v.position.z = .625f;
    completion.missing = true;
    EXPECT_EQ(pool.update(first, changed.data(), 4, after.data(), 3, nullptr), Pool::kInvalid);
    ASSERT_EQ(pool.live_allocation_count(), 3u);
    EXPECT_EQ(pool.retired_count(), 0u);
    ASSERT_TRUE(pool.valid_allocation(first, 3));
    EXPECT_EQ(pool.allocation(first).geometry_generation, old.geometry_generation);
    check_slice(pool, old, vertices, before);

    completion.missing = false;
    completion.busy = true;
    pool.free(first);
    EXPECT_FALSE(pool.valid_allocation(first, 3));
    // Only the designated sentinel can request a first upload. A stale index
    // must not allocate a replacement, advance retirement or touch the stores.
    EXPECT_EQ(pool.update(first, changed.data(), 4, after.data(), 3, nullptr), Pool::kInvalid);
    EXPECT_EQ(pool.update(Pool::kMaxAllocations, changed.data(), 4, after.data(), 3, nullptr),
              Pool::kInvalid);
    EXPECT_EQ(pool.live_allocation_count(), 2u);
    EXPECT_EQ(completion.polls, 0u);
    pool.reclaim();
    ASSERT_EQ(pool.retired_count(), 1u);
    const auto pending = pool.allocate(changed.data(), 4, after.data(), 3, nullptr);
    ASSERT_NE(pending, Pool::kInvalid);
    ASSERT_NE(pending, first);
    EXPECT_NE(pool.allocation(pending).block_index, old.block_index);
    EXPECT_EQ(completion.polls, 2u);
    check_slice(pool, old, vertices, before);
    glFinish();
    completion.busy = false;
    pool.reclaim();
    ASSERT_EQ(pool.retired_count(), 0u);
    const auto reused = pool.allocate(changed.data(), 4, after.data(), 3, "reuse");
    ASSERT_EQ(reused, first);
    const auto fresh = pool.allocation(reused);
    EXPECT_EQ(fresh.vertex_offset, old.vertex_offset);
    EXPECT_EQ(fresh.index_offset, old.index_offset);
    EXPECT_NE(fresh.geometry_generation, old.geometry_generation);
    const auto current = pool.allocation_handle(reused);
    ASSERT_EQ(pool.resolve(current), &pool.allocation(reused));
    EXPECT_EQ(current.geometry, stale.geometry);
    // Same slot, offsets and count. Only the upload generation distinguishes
    // the old allocation from the one currently consuming those bytes.
    auto wrong_block = current;
    wrong_block.geometry = pool.allocation_handle(second).geometry;
    for (const auto invalid : {stale, wrong_block, Pool::AllocationHandle{}}) {
        EXPECT_EQ(pool.resolve(invalid), nullptr);
        EXPECT_EQ(pool.update(invalid, vertices.data(), 4, before.data(), 3, nullptr),
                  Pool::kInvalid);
        pool.free(invalid);
        ASSERT_EQ(pool.resolve(current), &pool.allocation(reused));
        EXPECT_EQ(pool.retired_count(), 0u);
        EXPECT_EQ(pool.live_allocation_count(), 4u);
    }
    renderer.render("after", reused, changed, after);
    check_slice(pool, pool.allocation(anchor), vertices, padding);

    completion.missing = true;
    pool.free(reused);
    completion.missing = false;
    pool.reclaim();
    EXPECT_EQ(completion.denied, 2u);
    EXPECT_EQ(pool.retired_count(), 1u);
    const auto next = pool.allocate(vertices.data(), 4, before.data(), 3, nullptr);
    ASSERT_NE(next, Pool::kInvalid);
    EXPECT_NE(next, reused);
    EXPECT_NE(pool.allocation(next).block_index, fresh.block_index);
    check_slice(pool, fresh, changed, after);
    pool.destroy();
    EXPECT_EQ(pool.resolve(current), nullptr);

    GLint vao = -1, vbo = -1, target = 0, func = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &vbo);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &target);
    glGetIntegerv(GL_DEPTH_FUNC, &func);
    EXPECT_EQ(vao, 0);
    EXPECT_EQ(vbo, 0);
    EXPECT_EQ(static_cast<GLuint>(target), fbo);
    EXPECT_EQ(func, GL_GREATER);
    EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
    EXPECT_FALSE(glIsEnabled(GL_BLEND));
    EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
    capture.finish(
        renderer.draws, 0, "terrain/fbo/greater/no-cull/no-blend/vao0/vbo0", glGetError());
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteBuffers(1, &origin_buffer);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(2, textures.data());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
