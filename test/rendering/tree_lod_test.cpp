// tree rendering (tree rendering): unit + budget gate for the render-only tree LOD
// distance selection. These tests are OpenGL-free -- they exercise the pure
// selection logic in src/luminumbra_client/rendering/TreeLod.h that the G-Buffer
// pass uses to pick a per-instance LOD mesh by camera distance.
//
// Acceptance criteria covered:
//   * Near instances pick LOD0 (the unchanged full mesh) so the near field looks
//     identical to today.
//   * Selection is monotonic non-decreasing in distance and lands in the right
//     bucket at each threshold.
//   * Disabling LOD is a hard no-op (always LOD0).
//   * Path derivation matches the asset processor's "<stem>.lodN.lmesh" naming and
//     leaves LOD0 paths untouched.
//   * Visible-triangle BUDGET: a representative scattered grove draws strictly
//     fewer triangles with LOD on than the all-LOD0 baseline.

#include "luminumbra_client/rendering/HeldItemBudget.h"
#include "luminumbra_client/rendering/LodFade.h"
#include "luminumbra_client/rendering/MeshLod.h"
#include "luminumbra_client/rendering/TreeLod.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

using Luminumbra::Rendering::LodMeshPath;
using Luminumbra::Rendering::SelectTreeLod;
using Luminumbra::Rendering::TreeLodConfig;

namespace {

TreeLodConfig MakeConfig() {
    TreeLodConfig c;
    c.enabled = true;
    c.lod1Distance = 140.0f;
    c.lod2Distance = 320.0f;
    return c;
}

} // namespace

TEST(TreeLod, CrossfadeReversesWithoutChangingPixelOwnershipAndExpires) {
    Luminumbra::Rendering::LodFade fade;
    fade.select(1, 0, true);
    EXPECT_EQ(fade.mask(), 0);
    fade.select(2, 3, true);
    fade.select(3, 3, true);
    EXPECT_EQ(fade.mask(), 2);
    fade.select(3, 3, true);
    EXPECT_EQ(fade.mask(), 2);
    fade.select(4, 0, true);
    EXPECT_EQ(fade.mask(), -2);
    EXPECT_EQ(fade.source, 3);
    fade.select(5, 0, true);
    EXPECT_EQ(fade.mask(), -1);
    fade.select(6, 0, true);
    EXPECT_EQ(fade.mask(), 0);
    EXPECT_EQ(fade.source, -1);
    fade.select(7, 3, true);
    fade.select(8, 3, false);
    EXPECT_EQ(fade.mask(), 0);
    fade.select(10, 0, true);
    EXPECT_EQ(fade.mask(), 0);
}

TEST(TreeLod, OscillationCannotExtendTheDualDrawBudget) {
    using Luminumbra::Rendering::LodFade;
    LodFade fade;
    fade.select(1, 0, true);
    for (int i = 1; i < LodFade::steps; ++i) {
        fade.select(static_cast<std::uint64_t>(i + 1), i % 2, true);
        EXPECT_NE(fade.mask(), 0);
    }
    fade.select(static_cast<std::uint64_t>(LodFade::steps + 1), 0, true);
    EXPECT_EQ(fade.mask(), 0);
    EXPECT_EQ(fade.target, 0);
}

TEST(TreeLod, NearInstancesUseLod0) {
    const auto cfg = MakeConfig();
    EXPECT_EQ(SelectTreeLod(0.0f, cfg), 0);
    EXPECT_EQ(SelectTreeLod(10.0f, cfg), 0);
    EXPECT_EQ(SelectTreeLod(cfg.lod1Distance - 0.001f, cfg), 0);
}

TEST(TreeLod, MidDistancePicksLod1) {
    const auto cfg = MakeConfig();
    EXPECT_EQ(SelectTreeLod(cfg.lod1Distance, cfg), 1);
    EXPECT_EQ(SelectTreeLod((cfg.lod1Distance + cfg.lod2Distance) * 0.5f, cfg), 1);
    EXPECT_EQ(SelectTreeLod(cfg.lod2Distance - 0.001f, cfg), 1);
}

TEST(TreeLod, FarDistancePicksLod2) {
    const auto cfg = MakeConfig();
    EXPECT_EQ(SelectTreeLod(cfg.lod2Distance, cfg), 2);
    EXPECT_EQ(SelectTreeLod(cfg.lod3Distance - 0.001f, cfg), 2);
}

TEST(TreeLod, VeryFarPicksLod3Billboard) {
    const auto cfg = MakeConfig();
    EXPECT_EQ(SelectTreeLod(cfg.lod3Distance, cfg), 3);
    EXPECT_EQ(SelectTreeLod(5000.0f, cfg), 3);
}

TEST(TreeLod, StaticTailDoesNotMoveTreeHandoverOrBakeSource) {
    using namespace Luminumbra::Rendering;
    const auto cfg = MakeConfig();
    ASSERT_GT(kStaticPropLod4Distance, cfg.lod3Distance);
    std::array<int, kStaticPropLodCount> counts{};
    for (float distance : {cfg.lod3Distance,
                           kStaticPropLod4Distance - 1.f,
                           kStaticPropLod4Distance,
                           1500.f,
                           5000.f}) {
        const auto level = SelectStaticPropLod(distance);
        ASSERT_GE(level, 0);
        ASSERT_LT(level, kStaticPropLodCount);
        ++counts[static_cast<std::size_t>(level)];
        EXPECT_EQ(SelectTreeLod(distance, AuthoredTreeLodConfig(true)), 3);
        EXPECT_EQ(SelectTreeLod(distance, AuthoredTreeLodConfig(false)), 2);
    }
    EXPECT_EQ(counts, (std::array<int, 5>{0, 0, 0, 2, 3}));
    EXPECT_EQ(LodMeshPath("panel.lmesh", 4), "panel.lod4.lmesh");
    EXPECT_EQ(ImpostorBakeMeshPath("tree.lmesh"), "tree.lod3.lmesh");
}

TEST(TreeLod, SelectionIsMonotonicInDistance) {
    const auto cfg = MakeConfig();
    int prev = 0;
    for (float d = 0.0f; d <= 1000.0f; d += 5.0f) {
        const int lod = SelectTreeLod(d, cfg);
        EXPECT_GE(lod, prev) << "LOD must not decrease as distance grows (d=" << d << ")";
        EXPECT_GE(lod, 0);
        EXPECT_LT(lod, Luminumbra::Rendering::kTreeLodCount);
        prev = lod;
    }
}

TEST(TreeLod, DisabledIsAlwaysLod0) {
    TreeLodConfig cfg = MakeConfig();
    cfg.enabled = false;
    EXPECT_EQ(SelectTreeLod(0.0f, cfg), 0);
    EXPECT_EQ(SelectTreeLod(500.0f, cfg), 0);
    EXPECT_EQ(SelectTreeLod(99999.0f, cfg), 0);
}

TEST(TreeLod, NegativeOrNanDistanceClampsToLod0) {
    const auto cfg = MakeConfig();
    EXPECT_EQ(SelectTreeLod(-50.0f, cfg), 0);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    // All `>=` comparisons against NaN are false, so the function returns LOD0.
    EXPECT_EQ(SelectTreeLod(nan, cfg), 0);
}

TEST(TreeLod, Lod0PathIsUnchanged) {
    const std::string base = "data/models/trees/oak_leaves.lmesh";
    EXPECT_EQ(LodMeshPath(base, 0), base);
    // Defensive: negative also maps to base.
    EXPECT_EQ(LodMeshPath(base, -1), base);
}

TEST(TreeLod, LodPathInsertsSuffixBeforeExtension) {
    const std::string base = "data/models/trees/oak_leaves.lmesh";
    EXPECT_EQ(LodMeshPath(base, 1), "data/models/trees/oak_leaves.lod1.lmesh");
    EXPECT_EQ(LodMeshPath(base, 2), "data/models/trees/oak_leaves.lod2.lmesh");
}

TEST(TreeLod, LodPathAppendsWhenNoLmeshExtension) {
    EXPECT_EQ(LodMeshPath("tree_part", 1), "tree_part.lod1");
}

// Budget gate: model a scattered grove at increasing distances and confirm the
// per-frame visible-triangle count drops once LOD is on. We approximate the LOD
// triangle counts as monotonically decreasing fractions of the LOD0 budget
// (LOD0 = full, LOD1 = ~1/2, LOD2 = ~1/6) -- matching the asset_processor
// --emit-lods budgets -- and assert the LOD-on total is strictly smaller while
// the NEAREST trees still cost their full LOD0 triangle count (near field
// unchanged).
TEST(TreeLod, VisibleTriangleBudgetDropsWithLod) {
    const auto cfg = MakeConfig();
    // Representative LOD0 triangle count for one tree (all 3 parts combined).
    constexpr std::uint64_t kLod0Tris = 12000;
    // Fraction of LOD0 tris per LOD bucket (LOD1 ~ 1/2, LOD2 ~ 1/6, LOD3 billboard ~ 1/2000).
    const double kFrac[Luminumbra::Rendering::kTreeLodCount] = {1.0, 0.5, 1.0 / 6.0, 6.0 / 12000.0};

    std::uint64_t baselineTris = 0; // everything at LOD0
    std::uint64_t lodTris = 0;      // distance-selected LOD
    std::uint64_t nearBaseline = 0, nearLod = 0;

    // 400 trees scattered from the camera out to 600 units.
    const int kTrees = 400;
    for (int i = 0; i < kTrees; ++i) {
        const float dist = static_cast<float>(i) / static_cast<float>(kTrees) * 600.0f;
        const int lod = SelectTreeLod(dist, cfg);
        baselineTris += kLod0Tris;
        lodTris += static_cast<std::uint64_t>(kLod0Tris * kFrac[lod]);
        if (dist < cfg.lod1Distance) {
            nearBaseline += kLod0Tris;
            nearLod += static_cast<std::uint64_t>(kLod0Tris * kFrac[lod]);
        }
    }

    // Far-field optimization: LOD on draws strictly fewer triangles overall.
    EXPECT_LT(lodTris, baselineTris);
    // Near field is byte-identical: trees inside the LOD0 radius still cost full tris.
    EXPECT_EQ(nearLod, nearBaseline);
    // Sanity: meaningful savings (> 25% reduction) on this spread.
    EXPECT_LT(lodTris, baselineTris * 3 / 4);
}

namespace {
using namespace Luminumbra::Rendering;
using luminumbra::core::GraphicsPreset;

TEST(MeshLod, LiveProjectionAndPixelBudgets) {
    const float halfFov = std::acos(-1.f) / 6.f;
    const auto view = LodView::FromProjection(1080, 1.f / std::tan(halfFov));
    const float zoomed = std::atan(std::tan(halfFov) / 2.f);
    const auto ads = LodView::FromProjection(1080, 1.f / std::tan(zoomed));
    for (float e : {.005f, .3f, 1.f}) {
        const float world = view.switch_distance(e, 2);
        const float held = view.switch_distance(e, 1);
        EXPECT_NEAR(world, e * 270.f * std::sqrt(3.f), .0001f);
        EXPECT_NEAR(held, e * 540.f * std::sqrt(3.f), .0002f);
        EXPECT_FLOAT_EQ(held, 2 * world);
        EXPECT_NEAR(ads.switch_distance(e, 2), 2 * world, .0003f);
        EXPECT_NEAR(ads.switch_distance(e, 1), 2 * held, .0006f);
        const std::array errors{0.f, e};
        const auto select = [&](float distance, bool inHand) {
            return SelectMeshLod(view, distance, 1, errors, 0, -1, inHand).level;
        };
        EXPECT_EQ(select(.99f * world, false), 0);
        EXPECT_EQ(select(world, false), 1);
        EXPECT_EQ(select(.99f * held, true), 0);
        EXPECT_EQ(select(held, true), 1);
        EXPECT_EQ(SelectMeshLod(ads, world, 1, errors, 0, 1).level, 0);
        EXPECT_EQ(SelectMeshLod(view, world, 2, errors, 0, -1).level, 0);
    }
}

TEST(MeshLod, CameraSweepHasStrictEdgesAndAFlappingControl) {
    const auto sweep = [](float band) {
        const auto view = LodView::FromProjection(400, 1);
        const std::array errors{0.f, 1.f};
        std::array<int, 12> trace{};
        int previous = -1;
        std::size_t i = 0;
        for (float d :
             {80.f, 105.f, 95.f, 105.f, 110.f, 111.f, 95.f, 105.f, 95.f, 90.f, 89.f, 105.f}) {
            const auto choice = SelectMeshLod(view, d, 1, errors, 0, previous, false, false, band);
            trace.at(i++) = choice.level;
            previous = choice.history;
        }
        return trace;
    };
    const auto stable = sweep(.1f);
    EXPECT_EQ(stable, (std::array{0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 0, 0}));
    EXPECT_EQ(stable, sweep(.1f));
    EXPECT_EQ(sweep(0), (std::array{0, 1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 1}));
}

TEST(MeshLod, BiasAndPlacedHeroShiftDoNotAccumulate) {
    const auto low = LodPolicy::ForPreset(GraphicsPreset::Low);
    const auto mid = LodPolicy::ForPreset(GraphicsPreset::Medium);
    const auto ultra = LodPolicy::ForPreset(GraphicsPreset::Ultra);
    EXPECT_FLOAT_EQ(LodPolicy{}.bias, 1);
    EXPECT_FLOAT_EQ(low.bias, 1.3f);
    EXPECT_TRUE(low.coarsePlacedHeroes);
    EXPECT_FALSE(mid.coarsePlacedHeroes);
    EXPECT_FALSE(ultra.coarsePlacedHeroes);
    EXPECT_FLOAT_EQ(mid.bias, 1);
    EXPECT_FLOAT_EQ(ultra.bias, .8f);
    const std::array errors{0.f, 1.f, 2.f, 3.f};
    for (auto policy : {low, mid, ultra}) {
        const auto view = LodView::FromProjection(400, 1, policy);
        EXPECT_FLOAT_EQ(view.switch_distance(1, 2), 100 / policy.bias);
        EXPECT_FLOAT_EQ(view.switch_distance(2, 1), 400 / policy.bias);
        const auto d = 250 / policy.bias;
        const int hero = policy.bias == low.bias ? 2 : 1;
        EXPECT_EQ(SelectMeshLod(view, 0, 1, errors, 0, -1, false, true).level, hero - 1);
        const auto first = SelectMeshLod(view, d, 1, errors, 0, -1, false, true);
        EXPECT_EQ(first.level, hero);
        EXPECT_EQ(SelectMeshLod(view, d, 1, errors, 0, first.history, false, true).level, hero);
        EXPECT_EQ(SelectMeshLod(view, d, 1, errors, 0, -1, true, true).level, 1);
        EXPECT_EQ(SelectMeshLod(view, d, 1, errors, 0, -1).level, 2);
        EXPECT_EQ(SelectMeshLod(view, 1000, 1, errors, 0, 0, false, true).level, 3);
    }
}

TEST(MeshLod, HeldHeroTierAndAimOnlyOverrideTheDraw) {
    const auto low = LodPolicy::ForPreset(GraphicsPreset::Low);
    const auto normal = LodView::FromProjection(400, 1, low);
    const auto aiming = LodView::FromProjection(400, 2, low, true);
    const std::array errors{0.f, 1.f, 2.f, 3.f};
    const auto close = SelectMeshLod(normal, 1, 1, errors, 0, -1, true, true);
    EXPECT_EQ(close.level, 1);
    EXPECT_EQ(close.history, 0);
    EXPECT_EQ(SelectMeshLod(normal, 1, 1, errors, 0, -1, true).level, 0);
    const auto distantChoice = SelectMeshLod(aiming, 1000, 1, errors, 3, -1, true, true);
    EXPECT_EQ(distantChoice.level, 0);
    EXPECT_EQ(distantChoice.history, 3);
    EXPECT_EQ(SelectMeshLod(aiming, 1000, 1, errors, 3, -1).level, 3);
    const std::array<float, kStaticPropLodCount> unknown{};
    EXPECT_EQ(SelectMeshLod(normal, 1, 1, unknown, 0, -1, true, true).level, 1);
    EXPECT_EQ(SelectMeshLod(aiming, 1000, 1, unknown, 4, -1, true).level, 0);
}

TEST(HeldItemBudget, ExhaustsCheaperShadowsBeforeMainAndSkipsMissingLevels) {
    HeldItemDraw hero{.triangles = {60'000, 36'000, 21'000, 12'000}, .level = 0};
    std::array mainView{hero, hero};
    hero.select_shadow();
    std::array shadows{hero, hero, hero, hero};
    const auto stats = TrimHeldItems(shadows, mainView, false);
    for (const auto& draw : shadows) {
        EXPECT_EQ(draw.level, 3);
    }
    EXPECT_EQ(stats.shadow_trimmed, 36'000u);
    EXPECT_EQ(stats.main_trimmed, 24'000u);
    EXPECT_EQ(stats.omitted_draws, 0u);
    EXPECT_EQ(mainView.front().level, 1);
    EXPECT_EQ(mainView.back().level, 0);
    EXPECT_EQ(mainView.front().cost() + mainView.back().cost() + 4 * shadows.front().cost(),
              144'000u);
}

TEST(HeldItemBudget, AimPreservesDetailAndOnlyOmitsDrawsWhenNecessary) {
    const HeldItemDraw hero{.triangles = {60'000, 36'000}, .level = 0};
    std::array mainView{hero, hero};
    std::array shadows{hero};
    shadows.front().select_shadow();
    ASSERT_EQ(shadows.front().level, 1);
    const auto stats = TrimHeldItems(shadows, mainView, true);
    EXPECT_EQ(stats.shadow_trimmed, 36'000u);
    EXPECT_EQ(stats.main_trimmed, 0u);
    EXPECT_EQ(stats.omitted_draws, 1u);
    EXPECT_EQ(shadows.front().level, -1);
    EXPECT_EQ(mainView.front().level, 0);
    EXPECT_EQ(mainView.back().level, 0);

    std::array crowded{hero, hero, hero};
    EXPECT_EQ(TrimHeldItems({}, crowded, true).omitted_draws, 1u);
    EXPECT_EQ(crowded.front().level, -1);
    EXPECT_EQ(crowded.back().level, 0);
}

// Bushes followed the bands of single props: a near mesh to 140 m, and no fourth one.
TEST(MeshLod, BushesSwitchAtFixedDistancesPerSize) {
    const auto level = [](const LodView& view, float distance, float scale, int previous) {
        return SelectMeshLod(view,
                             distance,
                             scale,
                             BushLodChain(view).deviation,
                             SelectStaticPropLod(distance),
                             previous)
            .level;
    };
    for (const auto& view : {LodView::FromProjection(400, 1),
                             LodView::FromProjection(1080, 2.4f),
                             LodView::FromProjection(2160, 9)})
        for (const float scale : {.5f, 1.f, 1.7f}) {
            for (int next = 1; next <= 3; ++next) {
                const float at = kBushLodDistance[static_cast<std::size_t>(next - 1)] * scale;
                EXPECT_EQ(level(view, at * .999f, scale, -1), next - 1);
                EXPECT_EQ(level(view, at * 1.001f, scale, -1), next);
                // Walking to and fro on the spot does not flicker.
                EXPECT_EQ(level(view, at * 1.05f, scale, next - 1), next - 1);
                EXPECT_EQ(level(view, at * .95f, scale, next), next);
            }
            EXPECT_GE(level(view, 5000, scale, -1), 3);
        }
    // The quality setting moves the switches as it does for every other mesh.
    const auto low = LodView::FromProjection(1080, 2, LodPolicy::ForPreset(GraphicsPreset::Low));
    EXPECT_EQ(level(low, 16, 1, -1), 1);
    // Without a projection only the old bands are known.
    EXPECT_EQ(level({}, 100, 1, -1), 0);
}

TEST(MeshLod, MissingDeviationRetainsInclusiveLegacyBands) {
    const auto view = LodView::FromProjection(1080, 2, LodPolicy::ForPreset(GraphicsPreset::Low));
    const std::array unknown{0.f, -1.f, 0.f, 0.f, 0.f};
    for (float d : {0.f, 139.f, 140.f, 319.f, 320.f, 619.f, 620.f, 959.f, 960.f}) {
        const auto legacy = SelectStaticPropLod(d);
        EXPECT_EQ(SelectMeshLod(view, d, 1, {}, legacy, 4).level, legacy);
        EXPECT_EQ(SelectMeshLod(view, d, 1, unknown, legacy, 0, false, true).level, legacy);
    }
    const std::array mixed{0.f, .01f, 0.f, 1.f};
    EXPECT_EQ(SelectMeshLod(view, 10, 1, mixed, 0, -1).level, 1);
    EXPECT_EQ(SelectMeshLod(view, 320, 1, mixed, 2, 1).level, 2);
}
} // namespace
