#include "../performance/shieldrt_gl_harness.h"
#include "rendering/GBufferTargets.h"
#include "rendering/RenderContext.h"
#include "rendering/rhi/CoverageCapture.h"
#include "rendering/rhi/gl/Compute.h"

#include <array>
#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <string_view>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;

TEST(RhiMigration, CoverageBoundsAndRetiredSources) {
    EXPECT_TRUE(Rhi::coverage_extent_supported({4096, 4096}, 64));
    EXPECT_FALSE(Rhi::coverage_extent_supported({4097, 4096}));
    EXPECT_FALSE(Rhi::coverage_extent_supported({~0u, ~0u}));
    EXPECT_FALSE(Rhi::coverage_extent_supported({0, 1}));
    EXPECT_FALSE(Rhi::coverage_extent_supported({1, 0}));
    EXPECT_FALSE(Rhi::coverage_extent_supported({1, 1}, 0));
    EXPECT_FALSE(Rhi::coverage_extent_supported({1, 1}, 65));

    luminumbra_shieldrt::HiddenGlContext gl("coverage bounds");
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    GBuffer gb;
    CreateGBufferTargets(gb, registry, 3, 2);
    ASSERT_TRUE(Rhi::coverage_target_valid(gb, {3, 2}));
    EXPECT_FALSE(Rhi::coverage_target_valid(gb, {2, 3}));
    auto stale = gb;
    DestroyGBufferTargets(gb, registry);
    CreateGBufferTargets(gb, registry, 3, 2);
    ASSERT_TRUE(Rhi::coverage_target_valid(gb, {3, 2}));
    EXPECT_FALSE(Rhi::coverage_target_valid(stale, {3, 2}));
    float depth = std::numeric_limits<float>::quiet_NaN();
    Rhi::read_coverage_peak(stale, {3, 2}, depth);
    EXPECT_TRUE(std::isnan(depth));
    stale = gb;
    stale.images[1] = gb.images[2];
    EXPECT_FALSE(Rhi::coverage_target_valid(stale, {3, 2}));
    DestroyGBufferTargets(gb, registry);

    RenderContext context;
    context.registry = &registry;
    context.internal_width = 3;
    context.internal_height = 2;
    Rhi::StorageImage volume;
    const auto allocate = [&](u32 layers) {
        return volume.allocate(
            {Rhi::ImageFormat::Rgba16Float, 3, 2, layers, 1, Rhi::ViewDimension::Volume3D},
            "coverage.volume");
    };
    unsigned observed = 0;
    const auto accept = [&](const Rhi::CoveragePlane& plane) {
        if (plane.texture) {
            ++observed;
            EXPECT_EQ(plane.layers, 64u);
            EXPECT_EQ(plane.layer, (observed - 1) % 64u);
            const bool rgb = std::string_view(plane.name) == "fog-inscatter";
            EXPECT_EQ(plane.channels, rgb ? 3 : 1);
            EXPECT_EQ(plane.values.size(), rgb ? 18u : 6u);
            for (const auto value : plane.values)
                EXPECT_EQ(value, rgb ? 0.25f : 0.75f);
        }
        return true;
    };
    ASSERT_TRUE(
        volume.allocate({Rhi::ImageFormat::R32Float, 3, 2, 1, 1, Rhi::ViewDimension::Volume3D},
                        "coverage.wrong_format"));
    EXPECT_FALSE(Rhi::capture_coverage_sources(context, volume.handle(), {}, accept));
    ASSERT_TRUE(volume.allocate({Rhi::ImageFormat::Rgba16Float, 3, 2}, "coverage.wrong_dimension"));
    EXPECT_FALSE(Rhi::capture_coverage_sources(context, volume.handle(), {}, accept));
    ASSERT_TRUE(allocate(65));
    const auto retired = volume.handle();
    EXPECT_FALSE(Rhi::capture_coverage_sources(context, retired, {}, accept));
    ASSERT_TRUE(allocate(64));
    EXPECT_FALSE(Rhi::capture_coverage_sources(context, retired, {}, accept));
    EXPECT_EQ(observed, 0u);
    constexpr std::array value{0.25f, 0.25f, 0.25f, 0.75f};
    glClearTexImage(Rhi::Gl::image_name(volume.handle()), 0, GL_RGBA, GL_FLOAT, value.data());
    glPixelStorei(GL_PACK_SKIP_IMAGES, 2);
    ASSERT_TRUE(Rhi::capture_coverage_sources(context, volume.handle(), {}, accept));
    EXPECT_EQ(observed, 128u);

    unsigned visits = 0;
    EXPECT_FALSE(Rhi::capture_coverage_sources(
        context, volume.handle(), {}, [&](const Rhi::CoveragePlane& plane) {
            return !plane.texture || ++visits < 2;
        }));
    EXPECT_EQ(visits, 2u);
    GLint skip = 0;
    glGetIntegerv(GL_PACK_SKIP_IMAGES, &skip);
    EXPECT_EQ(skip, 2);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}
} // namespace
