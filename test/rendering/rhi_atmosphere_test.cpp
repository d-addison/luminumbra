#include "../performance/shieldrt_gl_harness.h"
#include "rendering/SkyAtmosphereLut.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {
using Luminumbra::Rendering::SkyAtmosphereLut;
using Luminumbra::TestSupport::MigrationCapture;

struct SkyDispatches {
    static inline PFNGLDISPATCHCOMPUTEPROC dispatch = nullptr;
    static inline unsigned count = 0;
    PFNGLCLIENTWAITSYNCPROC wait = glClientWaitSync;
    PFNGLFENCESYNCPROC fence = glFenceSync;

    static void APIENTRY record(GLuint x, GLuint y, GLuint z) {
        ++count;
        dispatch(x, y, z);
    }
    static GLenum APIENTRY complete(GLsync, GLbitfield, GLuint64) {
        // Complete the real commands independently of software-renderer scheduling.
        glFinish();
        return GL_ALREADY_SIGNALED;
    }
    static GLsync APIENTRY lose_fence(GLenum, GLbitfield) {
        return nullptr;
    }
    SkyDispatches() {
        count = 0;
        dispatch = glDispatchCompute;
        glDispatchCompute = record;
        glClientWaitSync = complete;
    }
    ~SkyDispatches() {
        glFenceSync = fence;
        glClientWaitSync = wait;
        glDispatchCompute = dispatch;
    }
    SkyDispatches(const SkyDispatches&) = delete;
    SkyDispatches& operator=(const SkyDispatches&) = delete;
};

std::vector<std::uint16_t> record_lut(MigrationCapture& capture,
                                      const std::string& label,
                                      GLuint texture,
                                      unsigned width,
                                      unsigned height) {
    std::vector<std::uint16_t> pixels(width * height * 3u);
    glGetTextureImage(texture,
                      0,
                      GL_RGB,
                      GL_HALF_FLOAT,
                      static_cast<GLsizei>(pixels.size() * sizeof(std::uint16_t)),
                      pixels.data());
    EXPECT_TRUE(std::ranges::any_of(pixels, [](auto value) { return value != 0; }));
    capture.plane(label,
                  width,
                  height,
                  "rgb16f",
                  width * 3u * sizeof(std::uint16_t),
                  std::as_bytes(std::span(pixels)));
    return pixels;
}

std::vector<std::uint16_t>
record_sky(MigrationCapture& capture, const std::string& label, const SkyAtmosphereLut& lut) {
    const auto sun = lut.sky_view_sun_dir();
    const auto ambient = lut.sky_ambient();
    const std::array values{sun.x, sun.y, sun.z, ambient.x, ambient.y, ambient.z};
    capture.plane(
        label + "-sun-ambient", 2, 1, "rgb32f", sizeof(values), std::as_bytes(std::span(values)));
    return record_lut(capture,
                      label,
                      lut.sky_view_texture(),
                      SkyAtmosphereLut::kSkyViewWidth,
                      SkyAtmosphereLut::kSkyViewHeight);
}

TEST(RhiMigration, LutGenerationAndPendingCopy) {
    luminumbra_shieldrt::HiddenGlContext context("atmosphere");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    const SkyDispatches commands;
    const glm::vec3 noon(0.0f, 1.0f, 0.0f);
    const auto dusk = glm::normalize(glm::vec3(-1.0f, 0.01f, -0.2f));
    constexpr auto deferred = SkyAtmosphereLut::Publication::Deferred;
    constexpr auto same_frame =
        SkyAtmosphereLut::select_publication({.interactive = true, .capture = true});
    SkyAtmosphereLut lut;
    lut.set_gpu_skyview_enabled(true);
    lut.prewarm_gpu_compute();
    ASSERT_TRUE(lut.initialize(noon));
    ASSERT_EQ(SkyDispatches::count, 3u);
    const auto generation = lut.completed_synchronous_tag();
    ASSERT_NE(generation, 0u);
    record_lut(capture,
               "transmittance",
               lut.transmittance_texture(),
               SkyAtmosphereLut::kTransmittanceWidth,
               SkyAtmosphereLut::kTransmittanceHeight);
    record_lut(capture,
               "multiscatter",
               lut.multiscatter_texture(),
               SkyAtmosphereLut::kMultiScatterWidth,
               SkyAtmosphereLut::kMultiScatterHeight);
    const auto initial = record_sky(capture, "initial", lut);
    const auto ambient = lut.sky_ambient();
    ASSERT_FALSE(lut.refresh_sky_view(dusk, nullptr, deferred));
    ASSERT_TRUE(lut.readback_pending());
    EXPECT_EQ(record_sky(capture, "pending", lut), initial);
    EXPECT_EQ(lut.sky_ambient(), ambient);
    ASSERT_TRUE(lut.refresh_sky_view(noon, nullptr, deferred));
    ASSERT_FALSE(lut.readback_pending());
    EXPECT_TRUE(lut.deferred_mapping_retained());
    const auto adopted = record_sky(capture, "adopted", lut);
    const auto dusk_ambient = lut.sky_ambient();
    EXPECT_NE(adopted, initial);
    EXPECT_NE(dusk_ambient, ambient);
    EXPECT_EQ(lut.sky_view_sun_dir(), glm::normalize(dusk));

    ASSERT_TRUE(lut.refresh_sky_view(noon, nullptr, same_frame));
    EXPECT_GT(lut.completed_synchronous_tag(), generation);
    EXPECT_EQ(record_sky(capture, "capture-noon", lut), initial);
    EXPECT_EQ(lut.sky_ambient(), ambient);
    ASSERT_TRUE(lut.refresh_sky_view(dusk, nullptr, same_frame));
    EXPECT_EQ(record_sky(capture, "capture-dusk", lut), adopted);
    EXPECT_EQ(lut.sky_ambient(), dusk_ambient);
    EXPECT_EQ(SkyDispatches::count, 6u);

    // Losing the fence after a real copy must publish the CPU result for this sun.
    glFenceSync = SkyDispatches::lose_fence;
    ASSERT_TRUE(lut.refresh_sky_view(noon, nullptr, deferred));
    EXPECT_EQ(SkyDispatches::count, 7u);
    EXPECT_FALSE(lut.readback_pending());
    EXPECT_FALSE(lut.deferred_mapping_retained());
    SkyAtmosphereLut cpu;
    ASSERT_TRUE(cpu.initialize(noon));
    EXPECT_EQ(record_sky(capture, "fallback", lut), record_sky(capture, "cpu", cpu));
    EXPECT_EQ(lut.sky_ambient(), cpu.sky_ambient());
    EXPECT_EQ(lut.sky_view_sun_dir(), noon);
    GLint program = -1, unpack = -1, active = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    EXPECT_EQ(program, 0);
    EXPECT_EQ(unpack, 0);
    EXPECT_EQ(active, GL_TEXTURE1);
    lut.destroy();
    capture.finish(0,
                   SkyDispatches::count,
                   std::to_string(program) + "/" + std::to_string(unpack) + "/" +
                       std::to_string(active),
                   glGetError());
}
} // namespace
