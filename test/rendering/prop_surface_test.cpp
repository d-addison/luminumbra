#include "rendering/PropSurface.h"
#include <gtest/gtest.h>

namespace {
using namespace Luminumbra::Rendering::PropSurface;

class Rows final : public Luminumbra::Props::MaterialResolver<Finish> {
    const Finish row{{0.1f, 0.08f, 0.05f},
                     {0.1f, 0.5f, 0.2f},
                     {0.6f, 0.2f, 0.1f},
                     glm::vec3(0.02f),
                     glm::vec3(0.92f),
                     0.25f,
                     0.35f};
    const Finish* Lookup(std::string_view id) const override {
        return id == "wood" ? &row : nullptr;
    }
};

TEST(SurfaceChannels, LinearResponseAndArmStayIndependentOfBase) {
    const Texel texel{128, 192, 255, 32};
    const auto mask = Decode(texel, {}, true);
    auto vertex = glm::vec4(128, 192, 255, 32) / 255.0f;
    const auto matches = [&](glm::vec4 value) {
        const auto v = Decode({}, value, true);
        return std::abs(mask.wind - v.wind) <= 1 / 255.0f &&
               std::abs(mask.wetting - v.wetting) <= 1 / 255.0f &&
               std::abs(mask.detail - v.detail) <= 1 / 255.0f &&
               std::abs(mask.transmission - v.transmission) <= 1 / 255.0f;
    };
    EXPECT_TRUE(matches(vertex));
    vertex.r = Linear(128);
    EXPECT_FALSE(matches(vertex));
    EXPECT_THROW(Decode(texel, vertex, true), std::invalid_argument);
    EXPECT_THROW(Decode({}, {}, true), std::invalid_argument);
    const auto plain = Decode({}, {}, false);
    EXPECT_EQ(plain.wind, 0);
    EXPECT_EQ(plain.wetting, 1);
    EXPECT_EQ(plain.detail, 1);
    EXPECT_EQ(plain.transmission, 0);
    const auto pixel = Base({128, 255, 0, 96}, {32, 128, 192, 255}, {0, 0, 1}, mask);
    EXPECT_NEAR(pixel.color.r, 0.21586f, 0.00001f);
    EXPECT_EQ(pixel.color.g, 1);
    EXPECT_FLOAT_EQ(pixel.opacity, 96 / 255.0f);
    EXPECT_FLOAT_EQ(pixel.occlusion, 32 / 255.0f);
    EXPECT_FLOAT_EQ(pixel.roughness, 128 / 255.0f);
    EXPECT_FLOAT_EQ(pixel.metalness, 192 / 255.0f);
}

TEST(SurfaceChannels, PremultipliedOrderBoundsAndSeamClipping) {
    const Rows rows;
    Stamp dark{Stratum::Damage, "chip", 3};
    dark.tint = glm::vec3(0);
    Stamp light{Stratum::Repair, "patch", 3};
    light.opacity = 0.5f;
    light.normal = {0, 1, 0};
    light.uv_to_mask[0].x = 2;
    const auto pixel =
        Base({255, 255, 255, 255}, {0, 255, 0, 255}, {0, 0, 1}, Decode({}, {}, false));
    const Layers marks(rows, "wood", std::array{light, dark});
    const auto inside = marks.Shade(pixel, {0.25f, 0.5f}, 3, {});
    EXPECT_FLOAT_EQ(inside.color.r, 0.5f);
    EXPECT_NEAR(glm::length(inside.normal), 1, 0.00001f);
    EXPECT_FLOAT_EQ(marks.Shade(pixel, {0.75f, 0.5f}, 3, {}).color.r, 0);
    EXPECT_FLOAT_EQ(marks.Shade(pixel, {0.25f, 0.5f}, 4, {}).color.r, 1);
    std::swap(dark.layer, light.layer);
    const Layers reversed(rows, "wood", std::array{light, dark});
    EXPECT_NE(reversed.Shade(pixel, {0.25f, 0.5f}, 3, {}).color.r, inside.color.r);
    EXPECT_THROW((Layers(rows, "wood", std::array{dark, dark})), std::invalid_argument);
    EXPECT_THROW((Layers(rows, "wood", std::array<Stamp, 9>{})), std::invalid_argument);
}

TEST(WearReadback, DownstreamWetnessAndRepairContrastOnResampledPatches) {
    const Rows rows;
    Stamp chip{Stratum::Damage, "chip", 1};
    chip.tint = glm::vec3(0.1f);
    chip.uv_to_mask[0].x = 2;
    Stamp patch{Stratum::Repair, "patch", 1};
    patch.tint = glm::vec3(0.7f);
    patch.uv_to_mask = chip.uv_to_mask;
    const Layers worn(rows, "wood", std::array{chip});
    const Layers repaired(rows, "wood", std::array{chip, patch});
    const auto base =
        Base({232, 232, 232, 255}, {0, 200, 0, 255}, {0, 0, 1}, Decode({}, {}, false));
    const auto wet = worn.Shade(base, {0.75f, 0.5f}, 1, {.wet = 1});
    EXPECT_GE(base.roughness - wet.roughness, 0.15f);
    EXPECT_LT(wet.color.r, base.color.r);
    const auto burnt = repaired.Shade(base, {0.25f, 0.5f}, 1, {.char_fraction = 1});
    EXPECT_FLOAT_EQ(burnt.color.r, 0.02f);
    for (int width : {32, 16, 8}) {
        int damaged = 0, patched = 0;
        for (int x = 0; x < width; ++x) {
            const glm::vec2 uv{(static_cast<float>(x) + 0.5f) / static_cast<float>(width), 0.5f};
            const auto before = worn.Shade(base, uv, 1, {});
            const auto after = repaired.Shade(base, uv, 1, {});
            // Neutral swatches have equal RGB and linear luminance.
            damaged += std::abs(before.color.r - base.color.r) >= 0.1f;
            patched += std::abs(after.color.r - before.color.r) >= 0.1f;
        }
        EXPECT_GE(damaged * 5, width);
        EXPECT_GE(patched * 5, width);
    }
}
} // namespace
