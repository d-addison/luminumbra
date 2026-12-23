#pragma once

#include "rendering/rhi/AsyncReadbackRing.h"
#include "rendering/rhi/gl/FrameBuffers.h"
#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace ComputeTest {
namespace Rhi = Luminumbra::Rendering::Rhi;

// Capture raw bytes only when comparing two builds on the same driver.
inline void Capture(const std::string& name, const void* data, std::size_t bytes) {
    if (const char* dir = std::getenv("LUMINUMBRA_COMPUTE_CAPTURE_DIR")) {
        std::ofstream out(std::filesystem::path(dir) / name, std::ios::binary);
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(bytes));
        out.close();
        EXPECT_TRUE(out.good()) << name;
    }
}

template<class Source>
void Consume(Source& source, void* data, std::size_t bytes) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const void* ready = nullptr;
    std::size_t size = 0;
    while (!source.consume(&ready, &size)) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        std::this_thread::yield();
    }
    ASSERT_NE(ready, nullptr);
    ASSERT_EQ(size, bytes);
    std::memcpy(data, ready, bytes);
}

inline void ReadBuffer(GLuint name, void* data, std::size_t bytes) {
    Rhi::AsyncReadbackRing ring;
    ASSERT_TRUE(ring.ensure(bytes, 2));
    ASSERT_TRUE(ring.begin());
    ASSERT_TRUE(ring.copy_region(Rhi::Gl::BorrowedBuffer(name, bytes).handle(), 0, 0, bytes));
    ring.submit();
    Consume(ring, data, bytes);
}

inline void ReadTexture(
    GLuint texture, GLint level, GLenum format, GLenum type, void* data, std::size_t bytes) {
    GLuint pack = 0;
    glCreateBuffers(1, &pack);
    glNamedBufferStorage(pack, static_cast<GLsizeiptr>(bytes), nullptr, 0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    glGetTextureImage(texture, level, format, type, static_cast<GLsizei>(bytes), nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    ReadBuffer(pack, data, bytes);
    glDeleteBuffers(1, &pack);
}

// Forward real driver commands. Coherent software implementations can hide a
// missing barrier in readback bytes, so also check its position and consumer bits.
class DispatchTrace {
public:
    DispatchTrace() {
        current = this;
        glad_glDispatchCompute = Dispatch;
        glad_glMemoryBarrier = Barrier;
    }
    ~DispatchTrace() {
        glad_glDispatchCompute = dispatch;
        glad_glMemoryBarrier = barrier;
        current = nullptr;
    }
    DispatchTrace(const DispatchTrace&) = delete;
    DispatchTrace& operator=(const DispatchTrace&) = delete;

    std::vector<GLbitfield> visibility;

private:
    static void GLAPIENTRY Dispatch(GLuint x, GLuint y, GLuint z) {
        current->visibility.push_back(0);
        current->dispatch(x, y, z);
    }
    static void GLAPIENTRY Barrier(GLbitfield bits) {
        if (!current->visibility.empty() && !current->visibility.back())
            current->visibility.back() = bits;
        current->barrier(bits);
    }
    inline static DispatchTrace* current = nullptr;
    PFNGLDISPATCHCOMPUTEPROC dispatch = glad_glDispatchCompute;
    PFNGLMEMORYBARRIERPROC barrier = glad_glMemoryBarrier;
};
} // namespace ComputeTest
