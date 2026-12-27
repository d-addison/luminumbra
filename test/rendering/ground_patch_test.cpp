#include "luminumbra_client/rendering/GroundPatch.h"

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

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
        EXPECT_FLOAT_EQ(x, GroundPatch::side * .5f + .5f);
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
    for (int z = 4992; z < 5008; ++z)
        for (int x = 4992; x < 5008; ++x)
            ASSERT_EQ(patch.Texels()[Slot(x, z)],
                      World(static_cast<float>(x) + .5f, static_cast<float>(z) + .5f));
    for (const auto& texel : patch.Texels())
        EXPECT_TRUE(texel.w == GroundPatch::unknown || texel.w > 7000.f) << texel.w;
    // Re-enter a previous window before the teleport has settled.
    Settle(patch, {0, 0});
    EXPECT_EQ(patch.Texels()[Slot(-41, 6)], World(-40.5f, 6.5f));
}

TEST(GroundPatch, SwitchingDetailClearsTheOuterRingAndRestoresBothNormalTaps) {
    GroundPatch patch;
    const glm::vec2 viewer(-.1f, .9f);
    Settle(patch, viewer);
    const auto check_edges = [&] {
        for (const int x : {-46, -45, 43, 44, 45})
            EXPECT_EQ(patch.Texels()[Slot(x, 0)], World(static_cast<float>(x) + .5f, .5f));
    };
    check_edges();
    constexpr int cells = GroundPatch::basic_side * GroundPatch::basic_side;
    for (int frame = 0; frame <= cells / GroundPatch::new_cells_per_frame; ++frame)
        patch.Follow(viewer, World, false);
    EXPECT_EQ(patch.Texels()[Slot(-28, 0)], World(-27.5f, .5f));
    EXPECT_EQ(patch.Texels()[Slot(43, 0)].w, GroundPatch::unknown);
    Settle(patch, viewer);
    check_edges();
}

TEST(GroundPatch, ResidentWaterReplacesTheGeneratedSheetAndStopsAtDrops) {
    struct Cell {
        int bed_mm;
        int level_mm;
    };
    struct Water {
        std::optional<Cell> centre;
        std::optional<Cell> diagonal;
        std::optional<Cell> north;

        std::optional<Cell> ResidentWaterAt(float x, float z) const {
            if (x == -.5f && z == .5f)
                return centre;
            if (x == 1.5f && z == -1.5f)
                return diagonal;
            if (x == -.5f && z == -1.5f)
                return north;
            return std::nullopt;
        }
        float WaterLevelAt(float, float) const {
            return 12.f;
        }
    } water;
    const auto level = [&](float height) {
        return GroundPatch::BankLevel(water, {-.5f, .5f}, height, {2, 2});
    };
    EXPECT_FLOAT_EQ(level(11.f), 12.f);
    water.centre = Cell{8000, 8750};
    EXPECT_FLOAT_EQ(level(8.f), 8.75f);
    water.centre = Cell{8000, 8000};
    EXPECT_EQ(level(8.f), GroundPatch::unknown);
    water.diagonal = Cell{8000, 8050};
    EXPECT_EQ(level(8.f), GroundPatch::unknown);
    water.diagonal = Cell{8000, 8500};
    EXPECT_EQ(level(8.f), GroundPatch::unknown);
    EXPECT_FLOAT_EQ(level(8.5f), 8.5f);
    // On a finer water grid that sheet is several cells away.
    EXPECT_EQ(GroundPatch::BankLevel(water, {-.5f, .5f}, 8.5f, {.5f, .5f}), GroundPatch::unknown);
    water.north = Cell{8000, 8250};
    EXPECT_FLOAT_EQ(level(8.3f), 8.25f);
    EXPECT_FLOAT_EQ(level(8.6f), 8.5f);
}

TEST(GroundPatch, WaterDepthPreservesPropHeightsAndDistinguishesDrySeaLevel) {
    const auto code = [](float packed) {
        return std::bit_cast<std::uint32_t>(packed) & 255u;
    };
    for (float height : {-3.19f, 0.f, .41f, 12.345f, 127.98f}) {
        for (float depth : {-.65f, -.2f, 0.f, .35f, 1.6f}) {
            const float packed = GroundPatch::BankHeight(height, height + depth);
            EXPECT_TRUE(std::isnormal(packed));
            EXPECT_NEAR(packed, height, .002f);
            ASSERT_NE(code(packed), 0u);
            const float surface = packed + (static_cast<float>(code(packed)) - 48.f) / 64.f;
            EXPECT_NEAR(surface, height + depth, .01f);
        }
        EXPECT_EQ(code(GroundPatch::BankHeight(height, GroundPatch::unknown)), 0u);
        EXPECT_EQ(code(GroundPatch::BankHeight(height, height - 2.f)), 0u);
    }
    const float bad = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(code(GroundPatch::BankHeight(0, bad)), 0u);
    EXPECT_EQ(GroundPatch::BankHeight(bad, 0), GroundPatch::unknown);
    EXPECT_EQ(code(GroundPatch::unknown), 0u);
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
