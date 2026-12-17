#include "luminumbra_client/rendering/passes/PassGlHelpers.h"
#include "luminumbra_client/rendering/rhi/AsyncReadbackRing.h"
#include "luminumbra_client/rendering/rhi/GpuFrameArena.h"
#include "luminumbra_client/rendering/rhi/Timestamps.h"
#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <vector>

namespace {
using Luminumbra::Rendering::Rhi::GpuFrameArena;
using Luminumbra::Rendering::Rhi::Gl::buffer_name;
using Use = GpuFrameArena::Use;

template<typename Function>
class ScopedGlEntry {
public:
    ScopedGlEntry(Function& entry, Function replacement)
        : m_entry(entry)
        , m_original(entry) {
        m_entry = replacement;
    }
    ~ScopedGlEntry() {
        m_entry = m_original;
    }
    ScopedGlEntry(const ScopedGlEntry&) = delete;
    ScopedGlEntry& operator=(const ScopedGlEntry&) = delete;

private:
    Function& m_entry;
    Function m_original;
};

GLenum APIENTRY BusyFence(GLsync, GLbitfield flags, GLuint64 timeout) {
    EXPECT_EQ(flags, static_cast<GLbitfield>(GL_SYNC_FLUSH_COMMANDS_BIT));
    EXPECT_EQ(timeout, 0u);
    return GL_TIMEOUT_EXPIRED;
}

GLenum APIENTRY FailedFence(GLsync, GLbitfield flags, GLuint64 timeout) {
    EXPECT_EQ(flags, static_cast<GLbitfield>(GL_SYNC_FLUSH_COMMANDS_BIT));
    EXPECT_EQ(timeout, 0u);
    return GL_WAIT_FAILED;
}

GLenum APIENTRY CompletedFence(GLsync, GLbitfield flags, GLuint64 timeout) {
    EXPECT_EQ(flags, static_cast<GLbitfield>(GL_SYNC_FLUSH_COMMANDS_BIT));
    EXPECT_EQ(timeout, 0u);
    // Finish actual commands before authorizing reuse, independent of llvmpipe
    // scheduling. The allocator itself must never call a blocking wait.
    glFinish();
    return GL_CONDITION_SATISFIED;
}

GLsync APIENTRY MissingFence(GLenum, GLbitfield) {
    return nullptr;
}

void* APIENTRY RejectMapping(GLenum, GLintptr, GLsizeiptr, GLbitfield) {
    return nullptr;
}

void* APIENTRY RejectOverflowMapping(GLenum target,
                                     GLintptr offset,
                                     GLsizeiptr length,
                                     GLbitfield access) {
    // The failure fixture has two primary regions and one overflow region,
    // with one requested byte rounded up to the queried binding alignments.
    GLint uniform_alignment = 0;
    GLint storage_alignment = 0;
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &uniform_alignment);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &storage_alignment);
    const auto stride = std::lcm(std::lcm(static_cast<GLsizeiptr>(uniform_alignment),
                                          static_cast<GLsizeiptr>(storage_alignment)),
                                 GLsizeiptr{4});
    if (length == stride) {
        return nullptr;
    }
    const auto original =
        reinterpret_cast<PFNGLMAPBUFFERRANGEPROC>(glfwGetProcAddress("glMapBufferRange"));
    return original(target, offset, length, access);
}

void APIENTRY RejectBuffer(GLsizei count, GLuint* buffers) {
    for (GLsizei index = 0; index < count; ++index) {
        buffers[index] = 0;
    }
}

void APIENTRY RejectAlignment(GLenum, GLint* value) {
    *value = 0;
}

void APIENTRY UnexpectedFinish() {
    ADD_FAILURE() << "The arena must not finish GPU work";
}

class GpuFrameArenaGl : public ::testing::Test {
protected:
    void SetUp() override {
        m_initialized = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(m_initialized);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        m_window = glfwCreateWindow(32, 32, "gpu_frame_arena", nullptr, nullptr);
        ASSERT_NE(m_window, nullptr);
        glfwMakeContextCurrent(m_window);
        m_loaded = gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)) != 0;
        ASSERT_TRUE(m_loaded);
    }

    void TearDown() override {
        if (m_loaded) {
            EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        }
        if (m_window != nullptr) {
            glfwDestroyWindow(m_window);
        }
        if (m_initialized) {
            glfwTerminate();
        }
    }

    static void Disjoint(const GpuFrameArena::Allocation& allocation,
                         const std::vector<GpuFrameArena::Allocation>& live) {
        for (const auto& previous : live) {
            if (previous.buffer == allocation.buffer) {
                EXPECT_TRUE(previous.offset + previous.bytes <= allocation.offset ||
                            allocation.offset + allocation.bytes <= previous.offset);
            }
        }
    }

    static void CopyMatches(const GpuFrameArena::Allocation& allocation) {
        const std::array<unsigned char, 13> expected{3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9};
        ASSERT_EQ(allocation.bytes, expected.size());
        std::memcpy(allocation.data, expected.data(), expected.size());
        GLuint destination = 0;
        glGenBuffers(1, &destination);
        glBindBuffer(GL_COPY_WRITE_BUFFER, destination);
        glBufferData(GL_COPY_WRITE_BUFFER,
                     static_cast<GLsizeiptr>(expected.size()),
                     nullptr,
                     GL_STREAM_READ);
        glBindBuffer(GL_COPY_READ_BUFFER, buffer_name(allocation.buffer));
        glCopyBufferSubData(GL_COPY_READ_BUFFER,
                            GL_COPY_WRITE_BUFFER,
                            static_cast<GLintptr>(allocation.offset),
                            0,
                            static_cast<GLsizeiptr>(expected.size()));
        std::array<unsigned char, 13> actual{};
        glGetBufferSubData(
            GL_COPY_WRITE_BUFFER, 0, static_cast<GLsizeiptr>(actual.size()), actual.data());
        EXPECT_EQ(actual, expected);
        glDeleteBuffers(1, &destination);
        glBindBuffer(GL_COPY_READ_BUFFER, 0);
    }

    static void FencePressure(PFNGLCLIENTWAITSYNCPROC poll) {
        GpuFrameArena arena;
        ASSERT_TRUE(
            arena.initialize({.region_bytes = 1024, .frame_regions = 1, .overflow_regions = 1}));
        ASSERT_TRUE(arena.begin_frame());
        const auto primary = arena.allocate(13, Use::Vertex);
        ASSERT_TRUE(primary);
        ASSERT_TRUE(arena.end_frame());
        const ScopedGlEntry<PFNGLCLIENTWAITSYNCPROC> busy(glad_glClientWaitSync, poll);
        const ScopedGlEntry<PFNGLFINISHPROC> no_finish(glad_glFinish, UnexpectedFinish);
        ASSERT_TRUE(arena.begin_frame());
        const auto overflow = arena.allocate(13, Use::Vertex);
        ASSERT_TRUE(overflow);
        EXPECT_TRUE(overflow.fallback);
        EXPECT_NE(overflow.buffer, primary.buffer);
        CopyMatches(overflow);
        EXPECT_EQ(arena.diagnostics().fallbacks, 1u);
        EXPECT_EQ(arena.diagnostics().fence_polls, 1u);
        EXPECT_EQ(arena.diagnostics().fence_waits, 0u);
        ASSERT_TRUE(arena.end_frame());
        ASSERT_TRUE(arena.begin_frame());
        EXPECT_FALSE(arena.allocate(13, Use::Vertex));
        EXPECT_FALSE(arena.allocate(13, Use::Vertex));
        EXPECT_EQ(arena.diagnostics().fence_polls, 2u);
        EXPECT_EQ(arena.diagnostics().refusals, 2u);
        EXPECT_EQ(arena.diagnostics().fence_waits, 0u);
        EXPECT_EQ(arena.storage_bytes(), 2u * arena.region_bytes());
        ASSERT_TRUE(arena.end_frame());
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_initialized = false;
    bool m_loaded = false;
};

TEST_F(GpuFrameArenaGl, SixFramesKeepAllUnsignalledRangesDisjointAndAligned) {
    GpuFrameArena arena;
    ASSERT_TRUE(arena.initialize());
    GLint uniform_alignment = 0;
    GLint storage_alignment = 0;
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &uniform_alignment);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &storage_alignment);
    EXPECT_EQ(arena.alignment(Use::Uniform), static_cast<std::size_t>(uniform_alignment));
    EXPECT_EQ(arena.alignment(Use::Storage), static_cast<std::size_t>(storage_alignment));
    const ScopedGlEntry<PFNGLCLIENTWAITSYNCPROC> busy(glad_glClientWaitSync, BusyFence);
    // Bounded fixture: 6 frames * 16 allocations, kept live by expired polls.
    std::vector<GpuFrameArena::Allocation> live;
    live.reserve(96);
    constexpr std::array uses{Use::Uniform, Use::Storage, Use::Vertex, Use::Indirect};
    for (std::size_t frame = 0; frame < 6; ++frame) {
        ASSERT_TRUE(arena.begin_frame());
        for (std::size_t index = 0; index < 16; ++index) {
            const auto use = uses[index % uses.size()];
            const auto allocation = arena.allocate(13, use, 12);
            ASSERT_TRUE(allocation);
            EXPECT_EQ(allocation.offset % arena.alignment(use), 0u);
            EXPECT_EQ(allocation.offset % 12u, 0u);
            EXPECT_EQ(allocation.fallback, frame >= 3);
            Disjoint(allocation, live);
            CopyMatches(allocation);
            live.push_back(allocation);
        }
        EXPECT_EQ(arena.diagnostics().bytes, 16u * 13u);
        EXPECT_EQ(arena.diagnostics().allocations, 16u);
        EXPECT_EQ(arena.diagnostics().fallbacks, frame >= 3 ? 16u : 0u);
        EXPECT_EQ(arena.diagnostics().fence_waits, 0u);
        ASSERT_TRUE(arena.end_frame());
    }
    ASSERT_TRUE(arena.begin_frame());
    EXPECT_FALSE(arena.allocate(13, Use::Uniform));
    EXPECT_EQ(arena.diagnostics().fence_polls, 4u);
    ASSERT_TRUE(arena.end_frame());
}

TEST_F(GpuFrameArenaGl, UnsignalledFenceUsesSeparateBufferWithoutWaiting) {
    FencePressure(BusyFence);
}

TEST_F(GpuFrameArenaGl, FailedPollAlsoQuarantinesStorage) {
    FencePressure(FailedFence);
}

TEST_F(GpuFrameArenaGl, WrapSkipsBusyPrimaryThenReusesOnlyCompletedRange) {
    GpuFrameArena arena;
    ASSERT_TRUE(arena.initialize({.region_bytes = 128, .frame_regions = 2, .overflow_regions = 1}));
    std::array<GpuFrameArena::Allocation, 2> original{};
    for (auto& range : original) {
        ASSERT_TRUE(arena.begin_frame());
        range = arena.allocate(32, Use::Vertex);
        ASSERT_TRUE(range);
        ASSERT_TRUE(arena.end_frame());
    }
    EXPECT_EQ(original[0].buffer, original[1].buffer);
    EXPECT_EQ(original[1].offset, arena.region_bytes());
    {
        const ScopedGlEntry<PFNGLCLIENTWAITSYNCPROC> busy(glad_glClientWaitSync, BusyFence);
        ASSERT_TRUE(arena.begin_frame());
        const auto alternate = arena.allocate(32, Use::Vertex);
        ASSERT_TRUE(alternate);
        EXPECT_TRUE(alternate.fallback);
        EXPECT_NE(alternate.buffer, original[0].buffer);
        ASSERT_TRUE(arena.end_frame());
    }
    const ScopedGlEntry<PFNGLCLIENTWAITSYNCPROC> ready(glad_glClientWaitSync, CompletedFence);
    ASSERT_TRUE(arena.begin_frame());
    const auto reused = arena.allocate(32, Use::Vertex);
    ASSERT_TRUE(reused);
    EXPECT_EQ(reused.buffer, original[1].buffer);
    EXPECT_EQ(reused.offset, original[1].offset);
    EXPECT_EQ(arena.diagnostics().fence_polls, 1u);
    ASSERT_TRUE(arena.end_frame());
}

TEST_F(GpuFrameArenaGl, EarlyReturnBalancesNestedMarkersAndTimingWithoutDriverSupport) {
    using namespace Luminumbra::Rendering::PassGl;
    const auto draw = [] {
        ScopedDebugGroup outer("god_rays");
        ScopedDebugGroup inner("aerial");
        return debug_group_depth();
    };
    ASSERT_EQ(debug_group_depth(), 0);
    GLint before = 0;
    glGetIntegerv(GL_DEBUG_GROUP_STACK_DEPTH, &before);
    EXPECT_EQ(draw(), 2);
    EXPECT_EQ(debug_group_depth(), 0);
    GLint after = 0;
    glGetIntegerv(GL_DEBUG_GROUP_STACK_DEPTH, &after);
    EXPECT_EQ(after, before);

    std::vector<std::string_view> events;
    group_timing() = {.owner = &events,
                      .begin =
                          [](void* owner, std::string_view label) {
                              auto& log = *static_cast<std::vector<std::string_view>*>(owner);
                              log.push_back(label);
                              return log.size() - 1;
                          },
                      .end =
                          [](void* owner, std::size_t index) {
                              auto& log = *static_cast<std::vector<std::string_view>*>(owner);
                              log.push_back(log.at(index));
                          }};
    {
        const ScopedGlEntry<PFNGLPOPDEBUGGROUPPROC> no_pop(glad_glPopDebugGroup, nullptr);
        EXPECT_EQ(draw(), 0);
    }
    group_timing() = {};
    EXPECT_EQ(events, (std::vector<std::string_view>{"god_rays", "aerial", "aerial", "god_rays"}));
    glGetIntegerv(GL_DEBUG_GROUP_STACK_DEPTH, &after);
    EXPECT_EQ(after, before);
}

void APIENTRY PendingTimestamp(GLuint, GLenum property, GLint* value) {
    EXPECT_EQ(property, static_cast<GLenum>(GL_QUERY_RESULT_AVAILABLE));
    *value = GL_FALSE;
}

void APIENTRY UnexpectedTimestampRead(GLuint, GLenum, GLuint64*) {
    ADD_FAILURE() << "An unavailable or cached timestamp must not issue a result read";
}

TEST_F(GpuFrameArenaGl, TimestampCacheExpiresOnRestampAndRetirement) {
    using Luminumbra::Rendering::Rhi::Timestamps;
    {
        const ScopedGlEntry<PFNGLQUERYCOUNTERPROC> missing(glad_glQueryCounter, nullptr);
        EXPECT_FALSE(Timestamps::supported());
    }
    // Exercise the driver adapter even on software, where timing reports are disabled.
    if (!Timestamps::counter_bits()) {
        EXPECT_FALSE(Timestamps::supported());
        return;
    }
    Timestamps::Query query;
    Timestamps::create(&query, 1);
    ASSERT_TRUE(query);
    EXPECT_FALSE(Timestamps::available(query));
    Timestamps::stamp(query);
    glFlush();
    const double deadline = glfwGetTime() + 5.0;
    while (!Timestamps::available(query) && glfwGetTime() < deadline)
        glfwPollEvents();
    ASSERT_TRUE(Timestamps::available(query));
    const auto cached = Timestamps::result(query);
    const ScopedGlEntry<PFNGLGETQUERYOBJECTIVPROC> late(glad_glGetQueryObjectiv, PendingTimestamp);
    const ScopedGlEntry<PFNGLGETQUERYOBJECTUI64VPROC> guard(glad_glGetQueryObjectui64v,
                                                            UnexpectedTimestampRead);
    EXPECT_TRUE(Timestamps::available(query));
    EXPECT_EQ(Timestamps::result(query), cached);
    Timestamps::stamp(query);
    EXPECT_FALSE(Timestamps::available(query));
    EXPECT_THROW(Timestamps::result(query), std::logic_error);
    Timestamps::destroy(&query, 1);
    Timestamps::Query replacement;
    Timestamps::create(&replacement, 1);
    EXPECT_NE(query, replacement);
    Timestamps::destroy(&query, 1);
    EXPECT_FALSE(Timestamps::available(query));
    Timestamps::destroy(&replacement, 1);
}

void APIENTRY UnexpectedAvailabilityPoll(GLuint, GLenum, GLint*) {
    ADD_FAILURE() << "A resolved later timestamp must cover the earlier one without a poll";
}

TEST_F(GpuFrameArenaGl, TimestampPairPollsOnlyTheLaterStamp) {
    using Luminumbra::Rendering::Rhi::Timestamps;
    if (!Timestamps::counter_bits())
        GTEST_SKIP() << "no timestamp counter";
    Timestamps::Query pair[2];
    Timestamps::create(pair, 2);
    ASSERT_TRUE(pair[0] && pair[1]);
    EXPECT_FALSE(Timestamps::pair_available(pair[0], pair[1]));
    Timestamps::stamp(pair[0]);
    Timestamps::stamp(pair[1]);
    glFlush();
    {
        const ScopedGlEntry<PFNGLGETQUERYOBJECTIVPROC> late(glad_glGetQueryObjectiv,
                                                            PendingTimestamp);
        const ScopedGlEntry<PFNGLGETQUERYOBJECTUI64VPROC> guard(glad_glGetQueryObjectui64v,
                                                                UnexpectedTimestampRead);
        EXPECT_FALSE(Timestamps::pair_available(pair[0], pair[1]));
    }
    const double deadline = glfwGetTime() + 5.0;
    while (!Timestamps::available(pair[1]) && glfwGetTime() < deadline)
        glfwPollEvents();
    ASSERT_TRUE(Timestamps::available(pair[1]));
    {
        const ScopedGlEntry<PFNGLGETQUERYOBJECTIVPROC> none(glad_glGetQueryObjectiv,
                                                            UnexpectedAvailabilityPoll);
        EXPECT_TRUE(Timestamps::pair_available(pair[0], pair[1]));
    }
    EXPECT_LE(Timestamps::result(pair[0]), Timestamps::result(pair[1]));
    Timestamps::destroy(pair, 2);
}

TEST_F(GpuFrameArenaGl, CompletedFenceReusesRegionAndResetsCounters) {
    GpuFrameArena arena;
    ASSERT_TRUE(
        arena.initialize({.region_bytes = 1024, .frame_regions = 1, .overflow_regions = 1}));
    ASSERT_TRUE(arena.begin_frame());
    const auto first = arena.allocate(13, Use::Uniform);
    ASSERT_TRUE(first);
    CopyMatches(first);
    ASSERT_TRUE(arena.end_frame());
    const ScopedGlEntry<PFNGLCLIENTWAITSYNCPROC> complete(glad_glClientWaitSync, CompletedFence);
    ASSERT_TRUE(arena.begin_frame());
    EXPECT_EQ(arena.diagnostics().allocations, 0u);
    const auto second = arena.allocate(13, Use::Uniform);
    ASSERT_TRUE(second);
    EXPECT_EQ(first.buffer, second.buffer);
    EXPECT_EQ(first.offset, second.offset);
    EXPECT_FALSE(second.fallback);
    CopyMatches(second);
    EXPECT_EQ(arena.diagnostics().fence_polls, 1u);
    EXPECT_EQ(arena.diagnostics().fence_waits, 0u);
    ASSERT_TRUE(arena.end_frame());
}

TEST_F(GpuFrameArenaGl, CapacityFallbackIsBoundedAndMissingFencesNeverPermitReuse) {
    GpuFrameArena arena;
    ASSERT_TRUE(
        arena.initialize({.region_bytes = 1024, .frame_regions = 1, .overflow_regions = 1}));
    ASSERT_TRUE(arena.begin_frame());
    const auto primary = arena.allocate(arena.region_bytes(), Use::Vertex);
    const auto overflow = arena.allocate(arena.region_bytes(), Use::Indirect);
    ASSERT_TRUE(primary);
    ASSERT_TRUE(overflow);
    EXPECT_FALSE(primary.fallback);
    EXPECT_TRUE(overflow.fallback);
    EXPECT_NE(primary.buffer, overflow.buffer);
    for (const GLuint buffer : {buffer_name(primary.buffer), buffer_name(overflow.buffer)}) {
        glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
        GLint flags = 0;
        glGetBufferParameteriv(GL_COPY_WRITE_BUFFER, GL_BUFFER_STORAGE_FLAGS, &flags);
        EXPECT_EQ(flags, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
        GLint mapped = 0;
        glGetBufferParameteriv(GL_COPY_WRITE_BUFFER, GL_BUFFER_MAPPED, &mapped);
        EXPECT_EQ(mapped, GL_TRUE);
    }
    EXPECT_FALSE(arena.allocate(1, Use::Vertex));
    EXPECT_EQ(arena.diagnostics().allocations, 2u);
    EXPECT_EQ(arena.diagnostics().fallbacks, 1u);
    EXPECT_EQ(arena.diagnostics().refusals, 1u);
    {
        const ScopedGlEntry<PFNGLFENCESYNCPROC> missing(glad_glFenceSync, MissingFence);
        EXPECT_FALSE(arena.end_frame());
    }
    const ScopedGlEntry<PFNGLCLIENTWAITSYNCPROC> complete(glad_glClientWaitSync, CompletedFence);
    ASSERT_TRUE(arena.begin_frame());
    EXPECT_FALSE(arena.allocate(1, Use::Vertex));
    EXPECT_EQ(arena.diagnostics().fence_polls, 0u);
    ASSERT_TRUE(arena.end_frame());
}

TEST_F(GpuFrameArenaGl, RealFenceCompletionRecyclesPrimaryAndOverflow) {
    GpuFrameArena arena;
    ASSERT_TRUE(
        arena.initialize({.region_bytes = 1024, .frame_regions = 1, .overflow_regions = 1}));
    ASSERT_TRUE(arena.begin_frame());
    const auto primary = arena.allocate(arena.region_bytes(), Use::Vertex);
    const auto overflow = arena.allocate(arena.region_bytes(), Use::Vertex);
    ASSERT_TRUE(primary);
    ASSERT_TRUE(overflow);
    // Use the upload handles directly. The later staging fence also proves
    // that both arena regions have retired before the next frame starts.
    primary.data[1] = std::byte{0x3d};
    overflow.data[2] = std::byte{0x7a};
    Luminumbra::Rendering::Rhi::AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(2));
    ASSERT_TRUE(ring.begin());
    ASSERT_TRUE(ring.copy_region(primary.buffer, 1, 0, 1));
    ASSERT_TRUE(ring.copy_region(overflow.buffer, 2, 1, 1));
    ASSERT_TRUE(arena.end_frame());
    ring.submit();
    const double deadline = glfwGetTime() + 5.0;
    while (!ring.poll() && glfwGetTime() < deadline)
        glfwPollEvents();
    const void* data = nullptr;
    std::size_t bytes = 0;
    ASSERT_TRUE(ring.consume(&data, &bytes));
    ASSERT_EQ(bytes, 2u);
    EXPECT_EQ(static_cast<const std::byte*>(data)[0], std::byte{0x3d});
    EXPECT_EQ(static_cast<const std::byte*>(data)[1], std::byte{0x7a});
    ASSERT_TRUE(arena.begin_frame());
    const auto reused_primary = arena.allocate(arena.region_bytes(), Use::Vertex);
    const auto reused_overflow = arena.allocate(arena.region_bytes(), Use::Vertex);
    ASSERT_TRUE(reused_primary);
    ASSERT_TRUE(reused_overflow);
    EXPECT_EQ(reused_primary.buffer, primary.buffer);
    EXPECT_EQ(reused_primary.offset, primary.offset);
    EXPECT_EQ(reused_overflow.buffer, overflow.buffer);
    EXPECT_EQ(reused_overflow.offset, overflow.offset);
    EXPECT_EQ(arena.diagnostics().fence_polls, 2u);
    EXPECT_EQ(arena.diagnostics().fence_waits, 0u);
    ASSERT_TRUE(arena.end_frame());
}

TEST_F(GpuFrameArenaGl, InvalidRequestsAndSequencingLeaveExistingBytesUsable) {
    GpuFrameArena arena;
    EXPECT_FALSE(arena.begin_frame());
    EXPECT_FALSE(arena.end_frame());
    EXPECT_FALSE(arena.allocate(1, Use::Vertex));
    ASSERT_TRUE(
        arena.initialize({.region_bytes = 1024, .frame_regions = 1, .overflow_regions = 1}));
    ASSERT_TRUE(arena.begin_frame());
    const auto first = arena.allocate(1, Use::Vertex);
    ASSERT_TRUE(first);
    EXPECT_FALSE(arena.initialize());
    EXPECT_FALSE(arena.begin_frame());
    EXPECT_FALSE(arena.allocate(0, Use::Vertex));
    EXPECT_FALSE(arena.allocate(arena.region_bytes() + 1u, Use::Vertex));
    EXPECT_FALSE(arena.allocate((std::numeric_limits<std::size_t>::max)(), Use::Vertex));
    EXPECT_FALSE(arena.allocate(1, Use::Vertex, 0));
    EXPECT_FALSE(arena.allocate(1, Use::Vertex, (std::numeric_limits<std::size_t>::max)()));
    EXPECT_FALSE(arena.allocate(1, static_cast<Use>(255)));
    const auto second = arena.allocate(13, Use::Vertex);
    ASSERT_TRUE(second);
    EXPECT_EQ(second.offset, 4u);
    EXPECT_EQ(first.buffer, second.buffer);
    CopyMatches(second);
    EXPECT_EQ(arena.diagnostics().allocations, 2u);
    EXPECT_EQ(arena.diagnostics().refusals, 6u);
    ASSERT_TRUE(arena.end_frame());
    EXPECT_FALSE(arena.end_frame());
    EXPECT_FALSE(arena.allocate(1, Use::Vertex));
    EXPECT_NE(buffer_name(first.buffer), 0u);
    arena.destroy();
    EXPECT_EQ(buffer_name(first.buffer), 0u);
    arena.destroy();
    EXPECT_EQ(arena.storage_bytes(), 0u);
    ASSERT_TRUE(arena.initialize());
    EXPECT_EQ(buffer_name(first.buffer), 0u);
}

TEST_F(GpuFrameArenaGl, ConfigurationBoundsRefuseBeforeAllocatingStorage) {
    GpuFrameArena arena;
    const std::array invalid{
        GpuFrameArena::Config{.region_bytes = 0, .frame_regions = 3, .overflow_regions = 3},
        GpuFrameArena::Config{.region_bytes = 1, .frame_regions = 0, .overflow_regions = 3},
        GpuFrameArena::Config{.region_bytes = 1, .frame_regions = 9, .overflow_regions = 3},
        GpuFrameArena::Config{.region_bytes = 1, .frame_regions = 3, .overflow_regions = 0},
        GpuFrameArena::Config{.region_bytes = 1, .frame_regions = 3, .overflow_regions = 9},
        GpuFrameArena::Config{.region_bytes = (std::numeric_limits<std::size_t>::max)(),
                              .frame_regions = 3,
                              .overflow_regions = 3},
        GpuFrameArena::Config{.region_bytes = GpuFrameArena::kMaxStorageBytes,
                              .frame_regions = 3,
                              .overflow_regions = 3}};
    for (const auto& config : invalid) {
        EXPECT_FALSE(arena.initialize(config));
        EXPECT_EQ(arena.storage_bytes(), 0u);
    }
    ASSERT_TRUE(arena.initialize({.region_bytes = 1, .frame_regions = 8, .overflow_regions = 8}));
    EXPECT_GE(arena.region_bytes(), 1u);
    EXPECT_EQ(arena.storage_bytes(), 16u * arena.region_bytes());
    ASSERT_TRUE(arena.begin_frame());
    ASSERT_TRUE(arena.end_frame());
}

TEST_F(GpuFrameArenaGl, InitializationFailuresReleasePartialStorageAndAllowRetry) {
    GpuFrameArena arena;
    {
        const ScopedGlEntry<PFNGLGETINTEGERVPROC> reject(glad_glGetIntegerv, RejectAlignment);
        EXPECT_FALSE(arena.initialize());
    }
    {
        const ScopedGlEntry<PFNGLGENBUFFERSPROC> reject(glad_glGenBuffers, RejectBuffer);
        EXPECT_FALSE(arena.initialize());
    }
    {
        const ScopedGlEntry<PFNGLMAPBUFFERRANGEPROC> reject(glad_glMapBufferRange, RejectMapping);
        EXPECT_FALSE(arena.initialize());
    }
    {
        const ScopedGlEntry<PFNGLMAPBUFFERRANGEPROC> reject(glad_glMapBufferRange,
                                                            RejectOverflowMapping);
        EXPECT_FALSE(
            arena.initialize({.region_bytes = 1, .frame_regions = 2, .overflow_regions = 1}));
    }
    EXPECT_EQ(arena.storage_bytes(), 0u);
    EXPECT_FALSE(arena.begin_frame());
    ASSERT_TRUE(arena.initialize());
    ASSERT_TRUE(arena.begin_frame());
    ASSERT_TRUE(arena.allocate(13, Use::Storage));
    // Destruction also supports a frame that has not been submitted/sealed.
}
} // namespace
