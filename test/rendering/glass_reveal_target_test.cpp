#include "rendering/rhi/gl/GlassRevealTarget.h"

#include <gtest/gtest.h>

#include <array>
#include <limits>

namespace {
using namespace Luminumbra::Rendering::Rhi::Gl;

constexpr GlassRevealDonor MatchingDonor() {
    return {.is_texture = true,
            .target = GL_TEXTURE_2D,
            .width = 64,
            .height = 32,
            .internal_format = GL_R16F,
            .min_filter = GL_NEAREST,
            .mag_filter = GL_NEAREST};
}

TEST(GlassRevealTarget, Non2DAndUnknownDonorsSelectPrivateWithoutAContext) {
    constexpr auto rectangle = [] {
        auto donor = MatchingDonor();
        donor.target = GL_TEXTURE_RECTANGLE;
        return donor;
    }();
    // Compile-time assertions also exercise the regression in compile-only builds.
    static_assert(GlassRevealDonorMismatch(rectangle, 64, 32) != nullptr);
    // Fixed coverage of every other texture target, plus unknown query values.
    constexpr std::array<GLint, 12> targets{0,
                                            -1,
                                            GL_TEXTURE_1D,
                                            GL_TEXTURE_RECTANGLE,
                                            GL_TEXTURE_3D,
                                            GL_TEXTURE_CUBE_MAP,
                                            GL_TEXTURE_CUBE_MAP_ARRAY,
                                            GL_TEXTURE_BUFFER,
                                            GL_TEXTURE_1D_ARRAY,
                                            GL_TEXTURE_2D_ARRAY,
                                            GL_TEXTURE_2D_MULTISAMPLE,
                                            GL_TEXTURE_2D_MULTISAMPLE_ARRAY};
    for (const GLint target : targets) {
        SCOPED_TRACE(target);
        auto donor = MatchingDonor();
        donor.target = target;
        EXPECT_STREQ(GlassRevealDonorMismatch(donor, 64, 32), "target");
    }
    EXPECT_EQ(GlassRevealDonorMismatch(MatchingDonor(), 64, 32), nullptr);
    EXPECT_STREQ(GlassRevealDonorMismatch({}, 64, 32), "not a texture");
    auto missing = MatchingDonor();
    missing.is_texture = false;
    EXPECT_STREQ(GlassRevealDonorMismatch(missing, 64, 32), "not a texture");

    // All shape/filter checks remain refusals, including partial/failed queries.
    constexpr std::array<GLint GlassRevealDonor::*, 5> fields{&GlassRevealDonor::width,
                                                              &GlassRevealDonor::height,
                                                              &GlassRevealDonor::internal_format,
                                                              &GlassRevealDonor::min_filter,
                                                              &GlassRevealDonor::mag_filter};
    constexpr std::array<const char*, 5> reasons{
        "width", "height", "internal format", "min filter", "mag filter"};
    for (std::size_t i = 0; i < fields.size(); ++i) {
        for (const GLint value : {0, -1, 1, std::numeric_limits<GLint>::max()}) {
            SCOPED_TRACE(i);
            SCOPED_TRACE(value);
            auto donor = MatchingDonor();
            donor.*fields[i] = value;
            EXPECT_STREQ(GlassRevealDonorMismatch(donor, 64, 32), reasons[i]);
        }
    }
}

TEST(GlassRevealTarget, IncompleteBorrowedAttachmentRetriesPrivateOnlyOnce) {
    static_assert(RetryGlassRevealAttachment(true, false));
    static_assert(!RetryGlassRevealAttachment(true, true));
    static_assert(!RetryGlassRevealAttachment(false, true));
    static_assert(!RetryGlassRevealAttachment(false, false));
    EXPECT_TRUE(RetryGlassRevealAttachment(true, false));
    EXPECT_FALSE(RetryGlassRevealAttachment(true, true));
    // Whether the private retry succeeds or fails, no further allocation is requested.
    EXPECT_FALSE(RetryGlassRevealAttachment(false, true));
    EXPECT_FALSE(RetryGlassRevealAttachment(false, false));
}
} // namespace
