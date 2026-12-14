#pragma once

#include "../HizPyramidReference.h"
#include "../rhi/Program.h"

#include <cstdint>
#include <filesystem>
#include <glad/glad.h>

namespace Luminumbra::Rendering {

struct GpuPassTimer;

// Hi-Z depth pyramid build: reduces a reversed-Z scene depth texture into an
// R32F mip chain with res/shaders/hiz_pyramid.comp. Each texel keeps the farthest
// (smallest) depth it covers, so a later occlusion test stays conservative. The
// sizing and odd-edge rules are documented in HizPyramidReference.h, which is also
// the exact CPU reference the tests compare against.
//
// The pass is disabled by default and is not wired into RenderPipeline: while
// disabled, prewarm and execute issue no GL call, create no program or texture,
// and change no GL state. It performs no culling and writes no draw commands.
class HizPyramidPass {
public:
    enum class Status : std::uint8_t {
        Disabled, // Pass is off; nothing was touched.
        Built,    // Every level was dispatched.
        Failed,   // Bad input or program/texture creation failed; nothing was dispatched.
    };

    struct Input {
        GLuint depth_texture = 0; // Sampleable 2D depth, reversed-Z, level 0 only.
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };

    HizPyramidPass() = default;
    ~HizPyramidPass() = default;
    HizPyramidPass(const HizPyramidPass&) = delete;
    HizPyramidPass& operator=(const HizPyramidPass&) = delete;

    void set_enabled(bool enabled) {
        m_enabled = enabled;
    }
    bool enabled() const {
        return m_enabled;
    }

    // Builds the compute program ahead of the first execute. Returns false when
    // the pass is disabled or the program cannot be built.
    bool prewarm(const std::filesystem::path& root_path);
    bool program_ready() const {
        return static_cast<bool>(m_program);
    }

    // Rebuilds the whole pyramid from the input depth. Leaves texture unit 0, image
    // unit 0 and the current program unbound; the pyramid is ready for texture
    // fetches and image access once this returns Built. The optional timer brackets
    // the dispatches with the pass GPU timestamps.
    Status execute(const Input& input,
                   const std::filesystem::path& root_path,
                   const GpuPassTimer* timer = nullptr);

    GLuint pyramid_texture() const {
        return m_pyramid;
    }
    std::uint32_t level_count() const {
        return m_level_count;
    }
    Hiz::Extent level_extent(std::uint32_t level) const {
        return level < m_level_count ? Hiz::LevelExtent(m_width, m_height, level) : Hiz::Extent{};
    }

    // Releases the program and the pyramid texture. The enabled flag is kept.
    void destroy();

private:
    struct UniformLocations {
        GLint src_level = -1;
        GLint src_size = -1;
        GLint dst_size = -1;
        GLint copy = -1;
    };

    bool ensure_program(const std::filesystem::path& root_path);
    bool ensure_pyramid(std::uint32_t width, std::uint32_t height);

    bool m_enabled = false;
    Rhi::Program m_program{};
    UniformLocations m_uniforms{};
    GLuint m_pyramid = 0;
    std::uint32_t m_width = 0;
    std::uint32_t m_height = 0;
    std::uint32_t m_level_count = 0;
};

} // namespace Luminumbra::Rendering
