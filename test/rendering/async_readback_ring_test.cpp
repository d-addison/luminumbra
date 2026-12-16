// Exercise the ring on a hidden GL context. Copies and persistent mappings
// are real. The reuse detector also injects busy and missing fences.
//
// The contract under test:
//   * submit issues the GPU copy + a fence and returns immediately (never waits).
//   * consume is a NON-BLOCKING poll: it returns the newest COMPLETED result, or
//     an ordinary "no result yet" state — it never stalls on the current frame.
//   * a stale (older) result stays available until its slot is reused.

#include "luminumbra_client/rendering/AsyncReadbackRing.h"

#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

// Minimal hidden GL 4.5 context (same shape as render_smoke_test.cpp's helper).
class HiddenGlContext {
public:
    HiddenGlContext() {
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        m_window = glfwCreateWindow(64, 64, "async_readback_ring_test", nullptr, nullptr);
        if (!m_window) {
            m_error = "glfwCreateWindow failed (no GL 4.5 context available)";
            return;
        }
        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            m_error = "gladLoadGLLoader failed";
            return;
        }
        m_ready = true;
    }
    ~HiddenGlContext() {
        if (m_window)
            glfwDestroyWindow(m_window);
        if (m_glfw_initialized)
            glfwTerminate();
    }
    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

// A GPU-resident source SSBO holding `bytes`.
GLuint make_source_ssbo(const std::vector<std::uint8_t>& bytes) {
    GLuint ssbo = 0;
    glGenBuffers(1, &ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(bytes.size()),
                 bytes.data(),
                 GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return ssbo;
}

using Luminumbra::Rendering::AsyncReadbackRing;
using Luminumbra::Rendering::Rhi::Gl::BorrowedBuffer;

bool poll_until_ready(AsyncReadbackRing& ring) {
    const double deadline = glfwGetTime() + 5.0;
    do {
        if (ring.poll())
            return true;
        glfwPollEvents();
    } while (glfwGetTime() < deadline);
    return false;
}

TEST(AsyncReadbackRing, SubmitNonBlockingThenConsumeResult) {
    HiddenGlContext ctx;
    if (!ctx.ready()) {
        GTEST_SKIP() << "no GL context: " << ctx.error();
    }

    constexpr std::size_t kN = 256;
    std::vector<std::uint8_t> src(kN);
    for (std::size_t i = 0; i < kN; ++i) {
        src[i] = static_cast<std::uint8_t>((i * 7 + 3) & 0xFF);
    }
    GLuint src_ssbo = make_source_ssbo(src);

    AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(kN, 3)) << "ring allocation failed";
    EXPECT_TRUE(ring.initialized());
    EXPECT_EQ(ring.depth(), 3);

    // A fresh ring has no completed result.
    const void* p = nullptr;
    std::size_t n = 0;
    EXPECT_FALSE(ring.consume(&p, &n)) << "fresh ring must report no result";

    // Submit a readback. submit must return immediately (no blocking wait).
    ASSERT_TRUE(ring.begin());
    ring.copy_region(BorrowedBuffer(src_ssbo, kN).handle(), 0, 0, kN);
    ring.submit();

    // A NON-DESTRUCTIVE poll on the submit frame is non-blocking: it may report
    // pending OR (if the tiny copy already finished) ready — but it must NEVER
    // hang, and it must not consume the result. We don't hard-assert "pending"
    // (that would race the GPU). poll leaves the result for consume below.
    (void)ring.poll();

    ASSERT_TRUE(poll_until_ready(ring));
    EXPECT_TRUE(ring.poll()) << "poll must leave the completed slot available";
    p = nullptr;
    n = 0;
    ASSERT_TRUE(ring.consume(&p, &n)) << "completed readback must be consumable";
    ASSERT_NE(p, nullptr);
    ASSERT_GE(n, kN);
    EXPECT_EQ(0, std::memcmp(p, src.data(), kN)) << "readback bytes must match source";

    // No new submit -> consume returns false (no NEWER result than the last).
    EXPECT_FALSE(ring.consume(&p, &n)) << "consume must not re-deliver the same result";

    glDeleteBuffers(1, &src_ssbo);
}

TEST(AsyncReadbackRing, SlotRotationDeliversNewestResult) {
    HiddenGlContext ctx;
    if (!ctx.ready()) {
        GTEST_SKIP() << "no GL context: " << ctx.error();
    }

    constexpr std::size_t kN = 128;
    AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(kN, 3));

    std::vector<std::uint8_t> a(kN, 0xAA), b(kN, 0xBB);
    GLuint sa = make_source_ssbo(a);
    GLuint sb = make_source_ssbo(b);

    const void* p = nullptr;
    std::size_t n = 0;

    std::uint64_t tag = 0;

    // First readback -> 0xAA.
    ASSERT_TRUE(ring.begin());
    ring.copy_region(BorrowedBuffer(sa, kN).handle(), 0, 0, kN);
    ring.submit(41);
    ASSERT_TRUE(poll_until_ready(ring));
    ASSERT_TRUE(ring.consume(&p, &n, &tag));
    EXPECT_EQ(tag, 41u);
    EXPECT_EQ(static_cast<const std::uint8_t*>(p)[0], 0xAA);

    // Second readback into the NEXT slot -> 0xBB; consume returns the newer one.
    ASSERT_TRUE(ring.begin());
    ring.copy_region(BorrowedBuffer(sb, kN).handle(), 0, 0, kN);
    ring.submit(73);
    ASSERT_TRUE(poll_until_ready(ring));
    ASSERT_TRUE(ring.consume(&p, &n, &tag));
    EXPECT_EQ(tag, 73u);
    EXPECT_EQ(static_cast<const std::uint8_t*>(p)[0], 0xBB)
        << "consume must deliver the newest completed slot";

    glDeleteBuffers(1, &sa);
    glDeleteBuffers(1, &sb);
}

// Mirrors the foliage consumer EXACTLY: two copy_regions into one slot
// -- a count at byte offset 8 of a "count" SSBO -> slot+0, then a blade array ->
// slot+4 -- then reconstruct count from slot+0 and blades from slot+4. This is the
// offset arithmetic / multi-region pattern the (currently-broken) FoliageInstancing
// gate cannot exercise, so it is validated here instead.
TEST(AsyncReadbackRing, FoliageStyleTwoRegionReadback) {
    HiddenGlContext ctx;
    if (!ctx.ready()) {
        GTEST_SKIP() << "no GL context: " << ctx.error();
    }

    // "count" SSBO laid out like FoliagePass m_count_ssbo:
    // [append@0][vtx=12@4][instanceCount@8][first@12][base@16].
    const std::uint32_t kBlades = 5;
    std::uint32_t count_buf[5] = {kBlades, 12u, kBlades, 0u, 0u};
    GLuint count_ssbo = 0;
    glGenBuffers(1, &count_ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, count_ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(count_buf), count_buf, GL_STATIC_DRAW);

    // "blade" SSBO of known 4-byte records (stand-in for InstanceRecord).
    std::vector<std::uint32_t> blades(kBlades);
    for (std::uint32_t i = 0; i < kBlades; ++i)
        blades[i] = 0xB1AD0000u | i;
    GLuint blade_ssbo = 0;
    glGenBuffers(1, &blade_ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, blade_ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(blades.size() * sizeof(std::uint32_t)),
                 blades.data(),
                 GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    constexpr std::size_t kCountBytes = sizeof(std::uint32_t);
    const std::size_t slot_bytes = kCountBytes + blades.size() * sizeof(std::uint32_t);

    AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(slot_bytes, 3));
    ASSERT_TRUE(ring.begin());
    // count: read draw_instance_count at byte offset 8 -> slot+0 (matches foliage).
    ring.copy_region(BorrowedBuffer(count_ssbo, sizeof(count_buf)).handle(),
                     sizeof(std::uint32_t) * 2,
                     0,
                     kCountBytes);
    // blades: whole array -> slot + kCountBytes (matches foliage).
    ring.copy_region(BorrowedBuffer(blade_ssbo, blades.size() * sizeof(std::uint32_t)).handle(),
                     0,
                     static_cast<std::ptrdiff_t>(kCountBytes),
                     blades.size() * sizeof(std::uint32_t));
    ring.submit();
    ASSERT_TRUE(poll_until_ready(ring));

    const void* slot = nullptr;
    std::size_t n = 0;
    ASSERT_TRUE(ring.consume(&slot, &n));
    std::uint32_t got_count = 0;
    std::memcpy(&got_count, slot, kCountBytes);
    EXPECT_EQ(got_count, kBlades) << "count must reconstruct from slot+0";
    const std::uint32_t* got_blades =
        reinterpret_cast<const std::uint32_t*>(static_cast<const char*>(slot) + kCountBytes);
    for (std::uint32_t i = 0; i < kBlades; ++i) {
        EXPECT_EQ(got_blades[i], blades[i]) << "blade " << i << " must match";
    }

    glDeleteBuffers(1, &count_ssbo);
    glDeleteBuffers(1, &blade_ssbo);
}

// Offscreen renders never swap buffers. Polling must flush their commands.
TEST(AsyncReadbackRing, PollProgressesWithoutExplicitFinish) {
    HiddenGlContext ctx;
    if (!ctx.ready()) {
        GTEST_SKIP() << "no GL context: " << ctx.error();
    }
    constexpr std::size_t kN = 64;
    std::vector<std::uint8_t> src(kN, 0x5Au);
    GLuint ssbo = make_source_ssbo(src);

    AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(kN, 3));
    ASSERT_TRUE(ring.begin());
    ring.copy_region(BorrowedBuffer(ssbo, kN).handle(), 0, 0, kN);
    ring.submit();

    ASSERT_TRUE(poll_until_ready(ring));
    const void* p = nullptr;
    std::size_t n = 0;
    ASSERT_TRUE(ring.consume(&p, &n));
    EXPECT_EQ(static_cast<const std::uint8_t*>(p)[0], 0x5Au);

    glDeleteBuffers(1, &ssbo);
}

GLenum APIENTRY NotReady(GLsync, GLbitfield, GLuint64 timeout) {
    EXPECT_EQ(timeout, 0u);
    return GL_TIMEOUT_EXPIRED;
}

GLsync APIENTRY NoFence(GLenum, GLbitfield) {
    return nullptr;
}

void APIENTRY RejectFinish() {
    ADD_FAILURE() << "Readback must not finish GPU work";
}

void APIENTRY RejectBufferRead(GLenum, GLintptr, GLsizeiptr, void*) {
    ADD_FAILURE() << "Readback must use the completed mapping";
}

TEST(AsyncReadbackRing, BusyOrUnfencedSlotNeverAuthorizesReuse) {
    HiddenGlContext ctx;
    ASSERT_TRUE(ctx.ready()) << ctx.error();
    struct RestoreEntries {
        PFNGLFINISHPROC finish = glad_glFinish;
        PFNGLGETBUFFERSUBDATAPROC read = glad_glGetBufferSubData;
        PFNGLFENCESYNCPROC fence = glad_glFenceSync;
        PFNGLCLIENTWAITSYNCPROC poll = glad_glClientWaitSync;
        ~RestoreEntries() {
            glad_glFinish = finish;
            glad_glGetBufferSubData = read;
            glad_glFenceSync = fence;
            glad_glClientWaitSync = poll;
        }
    } driver;
    glad_glFinish = RejectFinish;
    glad_glGetBufferSubData = RejectBufferRead;
    const std::vector<std::uint8_t> payload{31, 41, 59, 26};
    GLuint source = make_source_ssbo(payload);
    for (const bool missing : {false, true}) {
        AsyncReadbackRing ring;
        ASSERT_TRUE(ring.ensure(payload.size(), 2));
        for (std::uint64_t tag = 1; tag <= 2; ++tag) {
            ASSERT_TRUE(ring.begin());
            ring.copy_region(BorrowedBuffer(source, payload.size()).handle(), 0, 0, payload.size());
            if (missing)
                glad_glFenceSync = NoFence;
            ring.submit(tag);
            glad_glFenceSync = driver.fence;
        }
        glad_glClientWaitSync = NotReady;
        EXPECT_FALSE(ring.poll());
        EXPECT_FALSE(ring.consume(nullptr, nullptr));
        EXPECT_FALSE(ring.begin());
        glad_glClientWaitSync = driver.poll;
        if (missing)
            continue;
        const void* data = nullptr;
        std::size_t bytes = 0;
        std::uint64_t tag = 0;
        const auto consume_tag = [&](std::uint64_t expected) {
            const double deadline = glfwGetTime() + 5.0;
            do {
                if (ring.consume(&data, &bytes, &tag) && tag == expected)
                    return true;
                glfwPollEvents();
            } while (glfwGetTime() < deadline);
            return false;
        };
        ASSERT_TRUE(consume_tag(2));
        ASSERT_TRUE(ring.begin());
        ring.copy_region(BorrowedBuffer(source, payload.size()).handle(), 1, 0, payload.size() - 1);
        ring.submit(3);
        ASSERT_TRUE(consume_tag(3));
        ASSERT_EQ(bytes, payload.size() - 1);
        EXPECT_EQ(std::memcmp(data, payload.data() + 1, bytes), 0);
        EXPECT_FALSE(ring.consume(nullptr, nullptr));
    }
    glDeleteBuffers(1, &source);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(AsyncReadbackRing, RetiredImportsAndInvalidRangesCannotPublishPartialCopies) {
    HiddenGlContext ctx;
    ASSERT_TRUE(ctx.ready()) << ctx.error();
    GLuint source = make_source_ssbo({1, 2, 3, 4});
    AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(4));
    const auto stale = BorrowedBuffer(source, 4).handle();
    {
        const BorrowedBuffer live(source, 4);
        ASSERT_TRUE(ring.begin());
        EXPECT_TRUE(ring.copy_region(live.handle(), 0, 0, 2));
        EXPECT_FALSE(ring.copy_region(stale, 2, 2, 2));
        ring.submit();
        ASSERT_TRUE(ring.begin());
        EXPECT_FALSE(ring.copy_region(live.handle(), 3, 0, 2));
        ring.submit();
        ASSERT_TRUE(ring.begin());
        EXPECT_FALSE(ring.copy_region(live.handle(), 0, -1, 2));
        ring.submit();
    }
    // Establish that even completed submissions remain invalid.
    const auto fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    ASSERT_NE(fence, nullptr);
    const double deadline = glfwGetTime() + 5.0;
    GLenum status = GL_TIMEOUT_EXPIRED;
    while (status == GL_TIMEOUT_EXPIRED && glfwGetTime() < deadline)
        status = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    glDeleteSync(fence);
    ASSERT_TRUE(status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED);
    EXPECT_FALSE(ring.poll());
    EXPECT_TRUE(glIsBuffer(source));
    glDeleteBuffers(1, &source);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(AsyncReadbackRing, EnsureIsIdempotent) {
    HiddenGlContext ctx;
    if (!ctx.ready()) {
        GTEST_SKIP() << "no GL context: " << ctx.error();
    }
    AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(512, 3));
    // Same-or-smaller geometry is a no-op and must keep working.
    EXPECT_TRUE(ring.ensure(256, 3));
    EXPECT_TRUE(ring.ensure(512, 2));
    EXPECT_EQ(ring.depth(), 3);
    EXPECT_GE(ring.slot_bytes(), 512u);
}

//  (/,  ) — the ExposureMeter gate: the SHIPPED
// res/shaders/luminance_reduce.comp kernel, on a constant-luminance input,
// reduces to that exact luminance (the geometric mean of a constant is the
// constant), and the value round-trips through the ring WITHOUT any blocking
// call (bounded zero-timeout polls only — the  contract the metering
// servo relies on).
TEST(AsyncReadbackRing, ExposureMeterKernelReducesConstantSceneNonBlocking) {
    HiddenGlContext ctx;
    if (!ctx.ready()) {
        GTEST_SKIP() << "no GL context: " << ctx.error();
    }

    // Compile the shipped kernel from source root.
    const std::string comp_path =
        std::string(LUMINUMBRA_SOURCE_ROOT) + "/res/shaders/luminance_reduce.comp";
    std::ifstream file(comp_path);
    ASSERT_TRUE(file.is_open()) << "missing " << comp_path;
    std::stringstream source;
    source << file.rdbuf();
    const std::string src_str = source.str();
    const char* src_c = src_str.c_str();
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &src_c, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    char info_log[1024] = {};
    if (!ok)
        glGetShaderInfoLog(shader, sizeof(info_log), nullptr, info_log);
    ASSERT_TRUE(ok) << "luminance_reduce.comp failed to compile:\n" << info_log;
    GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    ASSERT_TRUE(ok) << "luminance_reduce.comp failed to link";
    glDeleteShader(shader);

    // A constant mid-grey scene: every sample's luminance == dot(c, Rec709) == c.
    constexpr float kGrey = 0.5f;
    GLuint scene = 0;
    glGenTextures(1, &scene);
    glBindTexture(GL_TEXTURE_2D, scene);
    std::vector<float> texels(static_cast<std::size_t>(64) * 64 * 4, kGrey);
    for (std::size_t i = 3; i < texels.size(); i += 4)
        texels[i] = 1.0f;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 64, 64, 0, GL_RGBA, GL_FLOAT, texels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    GLuint ssbo = 0;
    glGenBuffers(1, &ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(float), nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    glUseProgram(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, scene);
    glUniform1i(glGetUniformLocation(program, "u_scene"), 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo);
    glDispatchCompute(1, 1, 1);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);

    AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(sizeof(float), 3));
    ASSERT_TRUE(ring.begin());
    ring.copy_region(BorrowedBuffer(ssbo, sizeof(float)).handle(), 0, 0, sizeof(float));
    ring.submit();
    ASSERT_TRUE(poll_until_ready(ring));
    const void* p = nullptr;
    std::size_t n = 0;
    ASSERT_TRUE(ring.consume(&p, &n));
    ASSERT_GE(n, sizeof(float));
    float measured = 0.0f;
    std::memcpy(&measured, p, sizeof(float));
    // Rec.709 luma of constant grey == the grey; geometric mean of a constant ==
    // the constant. RGBA16F storage + log/exp round-trip: allow a small epsilon.
    EXPECT_NEAR(measured, kGrey, 0.005f)
        << "the reduce kernel drifted from the geometric-mean-luminance contract";

    glDeleteBuffers(1, &ssbo);
    glDeleteTextures(1, &scene);
    glDeleteProgram(program);
}

} // namespace
