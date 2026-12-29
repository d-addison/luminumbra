#include "luminumbra_client/rendering/GroundPatch.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

namespace Luminumbra::Rendering {
namespace {

glm::vec4 World(float x, float z) {
    return {.01f * x, .02f * z, .05f, .5f * x + z}; // Colour and height differ in every cell.
}

std::size_t Slot(int x, int z) {
    const auto wrap = [](int value) {
        return static_cast<std::size_t>((value % GroundPatch::side + GroundPatch::side) %
                                        GroundPatch::side);
    };
    return wrap(z) * GroundPatch::side + wrap(x);
}

void Settle(GroundPatch& patch, glm::vec2 viewer) {
    for (int frame = 0;
         frame <= GroundPatch::side * GroundPatch::side / GroundPatch::new_cells_per_frame;
         ++frame)
        patch.Follow(viewer, World);
}

TEST(GroundPatch, HoldsTheWorldAroundTheViewerOnBothSidesOfTheOrigin) {
    GroundPatch patch;
    for (const glm::vec2 viewer : {glm::vec2(0), glm::vec2(-317.5f, 90.2f)}) {
        Settle(patch, viewer);
        const glm::ivec2 centre(glm::floor(viewer));
        for (int z = -GroundPatch::side / 2; z < GroundPatch::side / 2; ++z)
            for (int x = -GroundPatch::side / 2; x < GroundPatch::side / 2; ++x) {
                const auto cell = centre + glm::ivec2(x, z);
                ASSERT_EQ(patch.Texels()[Slot(cell.x, cell.y)],
                          World(static_cast<float>(cell.x) + .5f, static_cast<float>(cell.y) + .5f))
                    << cell.x << ',' << cell.y;
            }
    }
}

TEST(GroundPatch, WalkingSamplesOnlyTheEnteringEdge) {
    GroundPatch patch;
    Settle(patch, {.5f, .5f});
    int samples = 0;
    patch.Follow({1.5f, .5f}, [&](float x, float z) {
        ++samples;
        EXPECT_FLOAT_EQ(x, 32.5f);
        return World(x, z);
    });
    EXPECT_EQ(samples, GroundPatch::side);
}

TEST(GroundPatch, ATeleportNeverShowsTheOldGround) {
    GroundPatch patch;
    Settle(patch, {0, 0});
    int samples = 0;
    EXPECT_TRUE(patch.Follow({5000.f, 5000.f}, [&](float x, float z) {
        ++samples;
        return World(x, z);
    }));
    EXPECT_EQ(samples, GroundPatch::new_cells_per_frame);
    for (const auto& texel : patch.Texels())
        EXPECT_TRUE(texel.w == GroundPatch::unknown || texel.w > 7000.f) << texel.w;
}

TEST(GroundPatch, DiggingShowsUpAndAStillWorldUploadsNothing) {
    GroundPatch patch;
    Settle(patch, {0, 0});
    EXPECT_FALSE(patch.Follow({0, 0}, World));
    bool changed = false;
    const auto dug = [](float x, float z) {
        return World(x, z) - glm::vec4(0, 0, 0, 2);
    };
    constexpr int frames = GroundPatch::side * GroundPatch::side / GroundPatch::revisits_per_frame;
    for (int frame = 0; frame < frames; ++frame)
        changed |= patch.Follow({0, 0}, dug);
    EXPECT_TRUE(changed);
    EXPECT_EQ(patch.Texels()[Slot(3, 4)], dug(3.5f, 4.5f));
}

TEST(GroundPatch, BadSamplesStayUnknown) {
    GroundPatch patch;
    const auto broken = [](float, float) {
        return glm::vec4(std::numeric_limits<float>::quiet_NaN());
    };
    patch.Follow({0, 0}, broken);
    EXPECT_FALSE(patch.Follow({std::numeric_limits<float>::infinity(), 0}, World));
    for (const auto& texel : patch.Texels())
        ASSERT_EQ(texel.w, GroundPatch::unknown);
}

TEST(GroundPatch, SkirtGrowsWithThePropWithinLimits) {
    EXPECT_FLOAT_EQ(ContactBand(.1f), .04f);
    EXPECT_FLOAT_EQ(ContactBand(2.f), .16f);
    EXPECT_FLOAT_EQ(ContactBand(40.f), .45f);
    EXPECT_EQ(ContactBand(std::numeric_limits<float>::infinity()), 0);
}

} // namespace
} // namespace Luminumbra::Rendering
