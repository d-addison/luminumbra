#include "luminumbra_client/rendering/kit/GrainTiles.h"
#include "luminumbra_client/rendering/static_scene/StaticGrain.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <memory>
#include <utility>

using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::SurfaceStateModel;

namespace {
constexpr std::array<float, 3> kEye{0, 0, 0};

// A one metre square whose UVs span `chart` units, `distance` metres ahead.
StaticDraw Square(float chart, double distance) {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->vertices = {{{0, 0, 0}, {0, 0, 1}, {0, 0}},
                      {{1, 0, 0}, {0, 0, 1}, {chart, 0}},
                      {{1, 1, 0}, {0, 0, 1}, {chart, chart}},
                      {{0, 1, 0}, {0, 0, 1}, {0, chart}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    StaticDraw draw;
    draw.mesh = mesh;
    draw.world_bounds.minimum = {0, 0, distance};
    draw.world_bounds.maximum = {0, 0, distance + 1};
    return draw;
}
} // namespace

TEST(GrainTiles, EveryLayerIsCentredRichAndSeamless) {
    for (std::size_t layer = 0; layer < kGrains.size(); ++layer) {
        const auto texels = GrainTile(static_cast<Grain>(layer));
        ASSERT_EQ(texels.size(), static_cast<std::size_t>(kGrainSide) * kGrainSide * 4);
        std::array<double, 4> total{};
        int low = 255, high = 0;
        double seam = 0, inside = 0;
        const auto height = [&](int x, int y) {
            return static_cast<int>(texels[static_cast<std::size_t>(y * kGrainSide + x) * 4 + 3]);
        };
        for (std::size_t i = 0; i < texels.size(); ++i)
            total.at(i % 4) += texels[i] / 255.0 / (kGrainSide * kGrainSide);
        for (int i = 0; i < kGrainSide; ++i) {
            for (int j = 0; j < kGrainSide; ++j) {
                low = std::min(low, height(i, j));
                high = std::max(high, height(i, j));
                if (j > 0)
                    inside += std::abs(height(j, i) - height(j - 1, i)) +
                              std::abs(height(i, j) - height(i, j - 1));
            }
            seam += std::abs(height(0, i) - height(kGrainSide - 1, i)) +
                    std::abs(height(i, 0) - height(i, kGrainSide - 1));
        }
        // Flat on average, so grain never tilts or mattes a whole surface.
        EXPECT_NEAR(total[0], .5, .01) << layer;
        EXPECT_NEAR(total[1], .5, .01) << layer;
        EXPECT_NEAR(total[2], .5, .01) << layer;
        EXPECT_EQ(low, 0) << layer;
        EXPECT_EQ(high, 255) << layer;
        EXPECT_LT(seam, 2 * inside / (kGrainSide - 1)) << layer << " repeats with a visible line";
    }
}

TEST(GrainTiles, MaterialWordsChooseTheRelief) {
    EXPECT_EQ(GrainFor("wood_weathered"), Grain::WoodGrain);
    EXPECT_EQ(GrainFor("stone_rough"), Grain::StoneGrain);
    EXPECT_EQ(GrainFor("cloth_woven"), Grain::ClothWeave);
    EXPECT_EQ(GrainFor("leather_grain"), Grain::LeatherGrain);
    for (const auto* id : {"", "_", "iron_worn", "glaze_salvaged", "woodland", "bone_dry"})
        EXPECT_EQ(GrainFor(id), Grain::None) << id;
}

TEST(StaticGrain, ScaleFollowsMetresRatherThanUvs) {
    const auto fine = Square(1, 0), dense = Square(4, 0);
    EXPECT_FLOAT_EQ(MetresPerUv(*fine.mesh), 1);
    EXPECT_FLOAT_EQ(MetresPerUv(*dense.mesh), .25f);
    const auto repeats = [](const StaticDraw& draw) {
        return SelectStaticGrain(draw, Grain::WoodGrain, MetresPerUv(*draw.mesh), kEye)
            .repeats_per_metre;
    };
    EXPECT_FLOAT_EQ(repeats(fine), kGrains[1].repeats_per_metre);
    EXPECT_FLOAT_EQ(repeats(dense) * 4, repeats(fine));
    auto doubled = Square(1, 0);
    doubled.model[0] = doubled.model[5] = doubled.model[10] = 2;
    EXPECT_FLOAT_EQ(repeats(doubled), 2 * repeats(fine));
    auto bare = Square(0, 0);
    EXPECT_EQ(MetresPerUv(*bare.mesh), 0);
    EXPECT_LT(SelectStaticGrain(bare, Grain::WoodGrain, 0, kEye).layer, 0);
}

TEST(StaticGrain, ParallaxAndGrainEndCloseToTheCamera) {
    const auto at = [](double distance, unsigned lod = 0, bool proxy = false) {
        auto draw = Square(1, distance);
        draw.lod_level = static_cast<std::uint8_t>(lod);
        draw.merged_proxy = proxy;
        return SelectStaticGrain(draw, Grain::StoneGrain, 1, kEye);
    };
    EXPECT_FLOAT_EQ(at(1).steps, 16);
    EXPECT_FLOAT_EQ(at(1).height_uv, .03f);
    EXPECT_EQ(at(1, 1).steps, 0);
    EXPECT_EQ(at(6).steps, 0);
    EXPECT_GT(at(6).fade, 0);
    EXPECT_LT(at(21).layer, 0);
    EXPECT_LT(at(1, 2).layer, 0);
    EXPECT_LT(at(1, 0, true).layer, 0);
    EXPECT_LT(SelectStaticGrain(Square(1, 1), Grain::None, 1, kEye).layer, 0);
}

TEST(GrainTiles, TheMaterialDecidesItsGrainWhateverItIsCalled) {
    auto draw = Square(1, 1);
    const auto authored = [&](const char* id, StaticGrain grain) {
        auto material = std::make_shared<StaticMaterial>();
        material->grain = grain;
        draw.material_id = id;
        draw.material = material;
        return GrainOf(draw);
    };
    for (const auto& [grain, tile] : {std::pair{StaticGrain::Cloth, Grain::ClothWeave},
                                      {StaticGrain::Wood, Grain::WoodGrain},
                                      {StaticGrain::Leather, Grain::LeatherGrain},
                                      {StaticGrain::Stone, Grain::StoneGrain}}) {
        const auto found = authored("m-7c1f", grain);
        EXPECT_EQ(found.grain, tile);
        EXPECT_FALSE(found.guessed);
    }
    // An authored "none" beats the word in the id.
    EXPECT_EQ(authored("painted_wood", StaticGrain::None).grain, Grain::None);
    // Older content falls back to the words, and says so for the log.
    EXPECT_EQ(authored("oak_plank", StaticGrain::Unset).grain, Grain::WoodGrain);
    EXPECT_TRUE(authored("oak_plank", StaticGrain::Unset).guessed);
    EXPECT_FALSE(authored("m-7c1f", StaticGrain::Unset).guessed);
}
