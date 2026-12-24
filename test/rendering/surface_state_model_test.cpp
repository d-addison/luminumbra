#include "rendering/PropFireState.h"
#include "rendering/PropSurface.h"
#include "rendering/RenderFrameTypes.h"
#include "rendering/SnowCoverModel.h"
#include "rendering/kit/SurfaceDetail.h"
#include "rendering/kit/SurfaceStateModel.h"
#include "rendering/static_scene/StaticFinishLod.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <glm/vec2.hpp>
#include <limits>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <numbers>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::SurfaceStateModel;

constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
constexpr float kInfinity = std::numeric_limits<float>::infinity();

TEST(SurfaceState, HeatRequiresAnActiveSourceAndSaturates) {
    EXPECT_EQ(Combustion(1, 0, false, false).ember_glow, 0);
    EXPECT_EQ(Combustion(0, 1, false, true).ember_glow, 0);
    EXPECT_EQ(Combustion(.5f, 0, true, false).ember_glow, .0625f);
    EXPECT_EQ(Combustion(2, 2, true, false).ember_glow, 1);
    EXPECT_EQ(Combustion(2, 2, true, false).char_fraction, 1);
    float previous = 0;
    for (int i = 1; i <= 100; ++i) {
        const float heat = static_cast<float>(i) / 100.f;
        const auto burning = Combustion(heat, .5f, true, false);
        EXPECT_GT(burning.ember_glow, previous);
        EXPECT_EQ(burning.ember_glow, Combustion(heat, .5f, false, true).ember_glow);
        previous = burning.ember_glow;
    }
}

TEST(SurfaceState, AccumulationReusesWeatherHistoryAndLocalCollection) {
    WeatherRenderState weather;
    weather.snow_intensity = 1;
    SnowCover::State snow;
    const auto sample = [&](float ambient, float up, glm::vec2 exposure) {
        return PropSurface::WeatherExposure(weather, snow, ambient, up, exposure);
    };
    const glm::vec2 open{1, 1};
    EXPECT_EQ(sample(-10, 1, open).snow, 0);
    EXPECT_EQ(sample(-10, 1, open).wet, 0);
    float previous = 0;
    for (int i = 0; i < 60; ++i) {
        SnowCover::Advance(snow, weather.snow_intensity, 0, 1);
        const auto fresh = sample(-5, 1, open);
        EXPECT_GT(fresh.snow, previous);
        EXPECT_EQ(fresh.snow, snow.cover01);
        previous = fresh.snow;
    }
    weather.surface.tick = 1;
    weather.surface.global = {.film = .8f, .pores = .2f};
    const auto cold = sample(-5, .5f, {.5f, 1});
    EXPECT_FLOAT_EQ(cold.snow, snow.cover01 * .25f);
    EXPECT_FLOAT_EQ(cold.frost, .05f);
    EXPECT_FLOAT_EQ(cold.ice, .1f);
    EXPECT_FLOAT_EQ(cold.wet, .2f);
    EXPECT_GT(sample(-5, 1, {1, 1.4f}).snow, snow.cover01);
    EXPECT_LT(sample(-5, 1, {1, .5f}).snow, snow.cover01);
    EXPECT_EQ(sample(-5, 1, {.5f, 3}).snow, .5f);
    EXPECT_FLOAT_EQ(sample(-2.5f, 1, open).snow, snow.cover01 * .5f);
    for (const auto& blocked : {sample(2, 1, open), sample(-5, -1, open), sample(-5, 1, {0, 1})}) {
        EXPECT_EQ(blocked.snow, 0);
        EXPECT_EQ(blocked.frost, 0);
        EXPECT_EQ(blocked.ice, 0);
    }
    EXPECT_EQ(sample(-5, 1, {0, 1}).wet, 0);
    weather = {};
    snow = {};
    EXPECT_EQ(sample(-5, 1, open).frost, 0);
    EXPECT_EQ(sample(-5, 1, open).ice, 0);
    weather.rain_intensity = .5f;
    EXPECT_EQ(sample(-5, 1, open).ice, .5f);
}

TEST(SurfaceState, ZoneVariationIsRepeatableAndBounded) {
    const auto clean = Modulate(0, 0, 0, 0);
    EXPECT_EQ(clean.albedo_scale, 1);
    EXPECT_EQ(clean.roughness_gain, 0);
    const auto worn = Modulate(7, 0, 1, 0);
    EXPECT_NE(worn.albedo_scale, Modulate(8, 0, 1, 0).albedo_scale);
    EXPECT_LT(worn.albedo_scale, clean.albedo_scale);
    EXPECT_GT(worn.roughness_gain, clean.roughness_gain);
    for (unsigned zone = 0; zone < 256; ++zone) {
        const auto saturated = Modulate(zone, 2, 3, 4);
        EXPECT_GE(saturated.albedo_scale, .59f);
        EXPECT_LE(saturated.albedo_scale, 1);
        EXPECT_GT(saturated.roughness_gain, 0);
        EXPECT_LE(saturated.roughness_gain, 1);
        EXPECT_EQ(saturated.albedo_scale, Modulate(zone, 1, 1, 1).albedo_scale);
        EXPECT_EQ(saturated.roughness_gain, Modulate(zone, 1, 1, 1).roughness_gain);
    }
}

TEST(SurfaceContact, SmoothEndpointsAndNoLeakageAboveTheSkirt) {
    const auto skirt = [](float height) {
        return Contact({true, height, .2f});
    };
    EXPECT_EQ(skirt(-1).material, 1);
    EXPECT_EQ(skirt(0).normal, 1);
    EXPECT_NEAR(skirt(.0001f).material, 1, 1e-6f);
    EXPECT_FLOAT_EQ(skirt(.1f).material, .5f);
    EXPECT_GT(skirt(.1999f).material, 0);
    EXPECT_LT(skirt(.1999f).material, 1e-6f);
    for (float height : {.2f, .20001f, 10.f, kInfinity, kNan}) {
        EXPECT_EQ(skirt(height).material, 0);
        EXPECT_EQ(skirt(height).normal, 0);
    }
    EXPECT_EQ(Contact({false, 0, .2f}).material, 0);
    EXPECT_EQ(Contact({true, 0, 0}).material, 0);
    EXPECT_EQ(Contact({true, 0, .2f, -1}).material, 0);
    EXPECT_EQ(Contact({true, 0, .2f, 1, -1}).normal, 0);
    const auto slope = Contact({true, 0, .2f, .6f, .5f});
    EXPECT_FLOAT_EQ(slope.material, .6f);
    EXPECT_FLOAT_EQ(slope.normal, .3f);
    EXPECT_FLOAT_EQ(skirt(-2).material, .5f);
    EXPECT_EQ(skirt(-kContactCellar).material, 0) << "soil must not reach a cellar";
}

TEST(SurfaceDetail, GrainLayersFadeAndParallaxIsBoundedAtLodZero) {
    constexpr auto grains = std::to_array(
        {Grain::ClothWeave, Grain::WoodGrain, Grain::LeatherGrain, Grain::StoneGrain});
    for (std::size_t index = 0; index < grains.size(); ++index) {
        const DetailRequest request{grains.at(index), 1, 200, .5f};
        const auto close = Detail({}, request);
        EXPECT_EQ(close.layer, static_cast<float>(index));
        EXPECT_GT(close.normal_scale, 0);
        EXPECT_GT(close.roughness_scale, 0);
        EXPECT_GT(close.repeats_per_metre, 0);
        EXPECT_EQ(close.steps, 24);
        EXPECT_EQ(close.height_uv, .04f);
        EXPECT_EQ(close.fade, 1);
        EXPECT_GT(Detail({4}, request).height_uv, 0);
        EXPECT_LT(Detail({4}, request).height_uv, close.height_uv);
        EXPECT_EQ(Detail({5}, request).steps, 0);
        const auto middle = Detail({10, 1}, request);
        EXPECT_EQ(middle.steps, 0);
        EXPECT_EQ(middle.height_uv, 0);
        EXPECT_GT(middle.mip_bias, close.mip_bias);
        EXPECT_EQ(middle.fade, 1);
        const auto fading = Detail({17.5f, 1}, request);
        EXPECT_GT(fading.mip_bias, middle.mip_bias);
        EXPECT_FLOAT_EQ(fading.fade, .5f);
        EXPECT_EQ(Detail({20}, request).layer, -1);
        EXPECT_EQ(Detail({1, 1}, request).steps, 0);
    }
    EXPECT_EQ(Detail({}, {}).layer, -1);
    EXPECT_EQ(Detail({}, {Grain::WoodGrain, 0, 16, .01f}).layer, -1);
    EXPECT_EQ(Detail({}, {Grain::WoodGrain, 1, 1, .01f}).steps, 4);
    EXPECT_EQ(Detail({}, {Grain::WoodGrain, 1, 12, 0}).steps, 0);
}

TEST(SurfaceDetail, SignedStretchPreservesGgxAreaAndExchangesAxes) {
    for (int i = 0; i <= 100; ++i) {
        const float roughness = static_cast<float>(i) / 100.f;
        for (float strength : {0.f, .25f, .75f, 1.f, 2.f}) {
            const auto [t, b] = Anisotropy({}, roughness, strength);
            const auto reversed = Anisotropy({}, roughness, -strength);
            EXPECT_EQ(t, reversed.roughness_b);
            EXPECT_EQ(b, reversed.roughness_t);
            EXPECT_GE(t, roughness);
            EXPECT_LE(t, 1);
            EXPECT_LE(b, roughness);
            EXPECT_GE(b, 0);
            EXPECT_NEAR(t * b, roughness * roughness, 2e-7f);
            if (strength == 0) {
                EXPECT_EQ(t, b);
            }
        }
    }
    EXPECT_EQ(Anisotropy({}, .25f, 1).roughness_t, .5f);
    EXPECT_EQ(Anisotropy({}, .25f, 2).roughness_b, .125f);
}

TEST(SurfaceDetail, ProjectedGgxIntegratesToUnityAcrossTheHemisphere) {
    // For s = sin(theta)^2 the projected solid angle is ds dphi / 2.
    constexpr int rings = 1024;
    constexpr int sectors = 96;
    for (float strength : {-1.f, 0.f, .5f, 1.f}) {
        const auto axes = Anisotropy({}, .7f, strength);
        double integral = 0;
        for (int i = 0; i < sectors; ++i) {
            const float phi = 2.f * std::numbers::pi_v<float> * static_cast<float>(i) / sectors;
            const float x = std::cos(phi);
            const float y = std::sin(phi);
            for (int j = 0; j < rings; ++j) {
                const float s = (static_cast<float>(j) + .5f) / rings;
                const float radius = std::sqrt(s);
                integral += Distribution(axes, radius * x, radius * y, std::sqrt(1.f - s));
            }
        }
        EXPECT_NEAR(integral * std::numbers::pi / (rings * sectors), 1., .001);
    }
    EXPECT_TRUE(std::isfinite(Distribution({0, 0}, 0, 0, 1)));
}

constexpr MetalFilm kFilm{1, 1, 1.5f, 400};
constexpr auto kWhite = std::to_array({1.f, 1.f, 1.f});

TEST(SurfaceDetail, FilmAttenuatesOnlyMetalsAndRespondsToAngleIorAndThickness) {
    const auto tint = Iridescence({}, kFilm, 1);
    EXPECT_EQ(tint, Iridescence({}, kFilm, 1));
    EXPECT_NE(tint.front(), tint.back());
    EXPECT_NE(tint, Iridescence({}, kFilm, .25f));
    EXPECT_NE(tint, Iridescence({}, {1, 1, 1.2f, 400}, 1));
    EXPECT_NE(tint, Iridescence({}, {1, 1, 1.5f, 800}, 1));
    EXPECT_EQ(Iridescence({}, {0, 1}, 1), kWhite);
    EXPECT_EQ(Iridescence({}, {1, 0}, 1), kWhite);
    EXPECT_EQ(Iridescence({}, {1, 1, 1.5f, 0}, 1), kWhite);
    for (float cosine : {0.f, .25f, .5f, 1.f}) {
        const auto rgb = Iridescence({}, {2, 2, 9, 1000}, cosine);
        EXPECT_EQ(rgb, Iridescence({}, {1, 1, 1.8f, 800}, cosine));
        for (float channel : rgb) {
            EXPECT_GE(channel, .14999f);
            EXPECT_LE(channel, 1);
        }
    }
}

TEST(SurfaceDetail, DistantAndCoarseViewsRevertToTheBaseMaterial) {
    const DetailRequest request{Grain::StoneGrain, 1, 12, .02f};
    for (const SurfaceView view : {SurfaceView{40, 0},
                                   SurfaceView{0, 2},
                                   SurfaceView{0, 4},
                                   SurfaceView{1, 0, true},
                                   SurfaceView{kNan, 0},
                                   SurfaceView{kInfinity, 0}}) {
        const auto detail = Detail(view, request);
        EXPECT_EQ(detail.layer, -1);
        EXPECT_EQ(detail.steps, 0);
        EXPECT_EQ(detail.fade, 0);
        const auto axes = Anisotropy(view, .42f, -.85f);
        EXPECT_EQ(axes.roughness_t, .42f);
        EXPECT_EQ(axes.roughness_b, .42f);
        EXPECT_EQ(Iridescence(view, kFilm, .5f), kWhite);
    }
    EXPECT_GT(Anisotropy({35, 1}, .4f, 1).roughness_t, .4f);
    EXPECT_NE(Iridescence({35, 1}, kFilm, .5f), kWhite);
}

TEST(SurfaceDetail, StaticFinishUsesNearestBoundsAndRetainsOtherLayers) {
    auto material = std::make_shared<StaticMaterial>();
    StaticDraw draw;
    draw.material = material;
    draw.world_bounds = {{0, 0, 0}, {100, 4, 4}};
    using Kind = StaticFinishKind;
    material->finish.kind = Kind::Brushed;
    EXPECT_EQ(SelectStaticFinish(draw, {1, 1, 1}).layer_scale, 1);
    EXPECT_EQ(SelectStaticFinish(draw, {-35, 1, 1}).layer_scale, .5f);
    EXPECT_EQ(SelectStaticFinish(draw, {140, 1, 1}).kind, Kind::Polished);
    material->finish.kind = Kind::Pearl;
    material->metallic = 0; // Kits admit pearl as a dielectric only.
    draw.lod_level = 1;
    EXPECT_EQ(SelectStaticFinish(draw, {}).kind, Kind::Pearl);
    draw.lod_level = 2;
    EXPECT_EQ(SelectStaticFinish(draw, {}).kind, Kind::Glossy);
    draw.lod_level = 0;
    draw.merged_proxy = true;
    EXPECT_EQ(SelectStaticFinish(draw, {}).kind, Kind::Glossy);
    material->metallic = 1;
    EXPECT_EQ(SelectStaticFinish(draw, {}).kind, Kind::Polished) << "filmed metal stays metal";
    material->finish.kind = Kind::Coat;
    EXPECT_EQ(SelectStaticFinish(draw, {}).kind, Kind::Coat);
    EXPECT_EQ(SelectStaticFinish(draw, {}).layer_scale, 1);
}

TEST(SurfaceState, SnowIsTheFreezingSignAndZoneIdsAreStable) {
    EXPECT_EQ(FreezingFromSnow(0), 0);
    EXPECT_EQ(FreezingFromSnow(kNan), 0);
    EXPECT_GT(FreezingFromSnow(.3f), 0);
    EXPECT_EQ(FreezingFromSnow(1), 1);
    // The published FNV-1a vectors keep grime identical on every platform.
    EXPECT_EQ(ZoneId(""), 0x811c9dc5u);
    EXPECT_EQ(ZoneId("a"), 0xe40c292cu);
    EXPECT_NE(ZoneId("wall"), ZoneId("roof"));
}

TEST(SurfaceState, LiveFireReachesTheInstanceAndCharOutlivesTheFlame) {
    using namespace Luminumbra::Components;
    entt::registry registry;
    const auto entity = registry.create();
    StaticInstanceSurface surface;
    const auto bytes = [&] {
        return std::bit_cast<std::array<std::uint8_t, 2>>(surface.story.reserved);
    };
    EXPECT_FALSE(ApplyPropFire(surface, registry, entity));
    EXPECT_EQ(surface.story.reserved, 0) << "an untouched prop keeps the neutral bytes";
    EXPECT_FALSE(ApplyPropFire(surface, registry, entity, {.5f, .25f, 0}));
    EXPECT_NEAR(bytes()[0], 128, 1);
    EXPECT_NEAR(bytes()[1], 64, 1);

    auto& fuel = registry.emplace<CombustibleComponent>(entity);
    auto& prop = registry.emplace<PropCombustionComponent>(entity);
    fuel.set_state(BurnState::Burning);
    prop.heat_milli = 1000;
    prop.char_milli = 600;
    EXPECT_TRUE(ApplyPropFire(surface, registry, entity));
    const auto burning = bytes();
    EXPECT_GT(burning[0], 0);
    EXPECT_GT(burning[1], 0);
    fuel.set_state(BurnState::Burnt);
    prop.heat_milli = 0;
    prop.char_milli = 1000;
    EXPECT_TRUE(ApplyPropFire(surface, registry, entity));
    EXPECT_GE(bytes()[0], burning[0]);
    EXPECT_EQ(bytes()[1], 0) << "a cold prop must stop glowing";
    prop.char_milli = 0;
    EXPECT_TRUE(ApplyPropFire(surface, registry, entity, {1, 0, 0}));
    EXPECT_EQ(bytes()[0], 255) << "authored char is the floor";
}

TEST(SurfaceState, InvalidMeasurementsCannotInjectNonFiniteValues) {
    for (float bad : {kNan, kInfinity, -kInfinity}) {
        const auto burn = Combustion(bad, bad, true, true);
        EXPECT_EQ(burn.ember_glow, 0);
        EXPECT_EQ(burn.char_fraction, 0);
        const auto frozen = Freeze({bad, 1, 1, 1, 1, 1, 1});
        EXPECT_EQ(frozen.snow, 0);
        EXPECT_EQ(frozen.frost, 0);
        EXPECT_EQ(frozen.ice, 0);
        EXPECT_EQ(Modulate(2, bad, bad, bad).roughness_gain, 0);
        EXPECT_EQ(Contact({true, 0, bad}).material, 0);
        EXPECT_EQ(Detail({}, {Grain::ClothWeave, bad}).layer, -1);
        EXPECT_EQ(Anisotropy({}, bad, bad).roughness_t, 0);
        EXPECT_EQ(Iridescence({}, {1, 1, bad, 400}, .5f), kWhite);
    }
}
} // namespace
