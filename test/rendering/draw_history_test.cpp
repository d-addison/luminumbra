#include "rendering/FarWorldSelection.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/rhi/GBufferDraw.h"
#include "rendering/rhi/StaticDraw.h"

#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>

namespace {
using namespace Luminumbra::Rendering;

TEST(DrawHistory, SharedEncoderUsesTheSelectedState) {
    RenderResourceRegistry registry;
    Rhi::Draw draw{{}, registry, {}, 1, 1, {}, Rhi::Dome{}, Rhi::BindingExit::Keep, {}};
    EXPECT_EQ(draw.history_class(), HistoryClass::Sky);
    draw.state = Rhi::Composite{};
    EXPECT_EQ(draw.history_class(), HistoryClass::Sky);
    draw.state = Rhi::Overlay{};
    EXPECT_EQ(draw.history_class(), HistoryClass::Transparent);
    draw.state = Rhi::Blend::SourceAlpha;
    EXPECT_EQ(draw.history_class(), HistoryClass::Transparent);
    draw.state = Rhi::Resolve{};
    EXPECT_EQ(draw.history_class(), HistoryClass::Other);
}

TEST(DrawHistory, InstanceAndShadowUseTheSameWindPolicy) {
    RenderResourceRegistry registry;
    const Rhi::GBufferBegin stage{registry, {}, {}, false, {}};
    const Rhi::GBufferProgram pipeline{stage, {}, false};
    Rhi::InstanceDraw draw{pipeline, {}, {}, 0, nullptr, 0, 0, false, false, false, false, {}};
    Rhi::CasterDraw caster{};
    EXPECT_EQ(draw.history_class(), HistoryClass::Rigid);
    EXPECT_EQ(caster.history_class(), HistoryClass::Rigid);
    draw.wind = caster.wind = 0.5f;
    EXPECT_EQ(draw.history_class(), HistoryClass::Foliage);
    EXPECT_EQ(caster.history_class(), HistoryClass::Foliage);
}

TEST(DrawHistory, MixedTileKeepsTheWaterSuffixSeparate) {
    FarWorldDrawCommand tile;
    tile.index_count = 12;
    EXPECT_EQ(tile.history_class(11), HistoryClass::Rigid);
    tile.diagnostic_water_indices = 6;
    EXPECT_EQ(tile.history_class(5), HistoryClass::Rigid);
    EXPECT_EQ(tile.history_class(6), HistoryClass::Water);
    EXPECT_EQ(tile.history_class(11), HistoryClass::Water);
    tile.diagnostic_water_indices = 12;
    EXPECT_EQ(tile.history_class(0), HistoryClass::Water);
}

TEST(DrawHistory, OnlyBlendedAuthoredSurfacesUseTransparencyMotion) {
    auto material = std::make_shared<StaticMaterial>();
    StaticDraw draw;
    draw.material = material;
    EXPECT_EQ(Rhi::history_class(draw), HistoryClass::Rigid);
    material->alpha_mode = StaticAlphaMode::Mask;
    EXPECT_EQ(Rhi::history_class(draw), HistoryClass::Rigid);
    material->alpha_mode = StaticAlphaMode::Blend;
    EXPECT_EQ(Rhi::history_class(draw), HistoryClass::Transparent);
}
} // namespace
