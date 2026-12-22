#include "luminumbra_client/rendering/WeatherRenderBridge.h"
#include "luminumbra_common/world/BiomeTable.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>

namespace {

using namespace Luminumbra;
using namespace Luminumbra::Rendering::WeatherBridge;
using Json = nlohmann::json;

World::BiomeTable Table(const Json& environment, float width = 16, const Json& other = nullptr) {
    auto source = Json::parse(R"({
        "schema":"luminumbra.biome_table.v1",
        "biomes":[
            {"id":9,"surface":{},"climate":{"temperature":[-1,0]}},
            {"id":4,"surface":{}}
        ]
    })");
    source["blend_width_m"] = width;
    if (!environment.is_null())
        source.at("biomes").front()["environment"] = environment;
    if (!other.is_null())
        source.at("biomes").back()["environment"] = other;
    return World::BiomeTable::Load("memory.json", [&](const auto&, std::string& bytes) {
        bytes = source.dump();
        return true;
    });
}

World::BiomeBlend At(const World::BiomeTable& table, float metres) {
    World::BiomeClimateSample climate;
    climate.rates[3] = .0625f;
    climate.values[3] = metres * climate.rates[3];
    return table.blend(climate);
}

TEST(BiomeEnvironment, OmissionAndExplicitDefaultsPreserveGlobalOutputAndIdentity) {
    const auto base = Table(nullptr);
    const auto defaults = Table(Json::parse(R"({
        "wetness_bias":0,"wind_strength":1,"gust_scale":1,
        "weather_weights":{"clear":1,"overcast":1,"rain":1,"snow":1,"fog":1},
        "day_tint":[1,1,1],"night_tint":[1,1,1],"ambient_sounds":[]
    })"));
    ASSERT_TRUE(base.ok());
    ASSERT_TRUE(defaults.ok());
    EXPECT_EQ(base.content_hash(), defaults.content_hash());
    EXPECT_TRUE(defaults.warnings().empty());
    const Systems::WeatherSample original{Systems::WeatherCategory::Rain, .6f, .4f, {-3, 4}};
    Systems::SurfaceWeather history;
    history.tick = 77;
    history.global = {.25f, .375f, .75f, .125f};
    for (const auto* table : {&base, &defaults}) {
        EXPECT_FALSE(table->has_environment());
        const auto blend = At(*table, -2);
        EXPECT_TRUE(table->ambient_mix(blend).empty());
        const auto a = table->atmosphere(blend);
        EXPECT_EQ(a, World::BiomeAtmosphere{});
        const auto sample = LocalSample(original, a);
        const auto state = BuildWeatherRenderState(sample, &history, a);
        const auto cloud = BuildCloudRenderState(sample, 99, {0, -1, 0}, a);
        EXPECT_EQ(state.surface, history);
        EXPECT_EQ(cloud.scroll_offset, BuildCloudRenderState(original, 99).scroll_offset);
        const auto capture = [](const auto& w, const auto& c, glm::vec3 tint) {
            const std::array channels{w.wetness,
                                      w.rain_intensity,
                                      w.snow_intensity,
                                      w.fog_density,
                                      w.storm_intensity,
                                      w.wind_strength,
                                      w.wind_direction.x,
                                      w.wind_direction.z,
                                      c.coverage_amount,
                                      c.shadow_strength,
                                      c.biome_variation,
                                      tint.r,
                                      tint.g,
                                      tint.b};
            return std::bit_cast<std::array<std::uint8_t, sizeof(channels)>>(channels);
        };
        EXPECT_EQ(capture(state, cloud, a.tint(.35f)),
                  capture(BuildWeatherRenderState(original, &history),
                          BuildCloudRenderState(original, 99),
                          glm::vec3(1)));
    }
}

TEST(BiomeEnvironment, BothSidesFollowSurfaceBandIncludingOverlapAndZeroWidth) {
    const auto env = Json::parse(R"({
        "wetness_bias":0.5,"wind_strength":0,"gust_scale":2,
        "weather_weights":{"rain":0},"day_tint":[0,1,2],"night_tint":[2,1,0],
        "ambient_sounds":["frogs"]
    })");
    const auto table = Table(env);
    ASSERT_TRUE(table.ok());
    ASSERT_TRUE(table.has_environment());
    EXPECT_TRUE(table.warnings().empty());
    for (const float distance : {-8.f, -4.f, 0.f, 4.f, 8.f}) {
        SCOPED_TRACE(distance);
        const auto blend = At(table, distance);
        const float left = .5f - distance / 16;
        const auto a = table.atmosphere(blend);
        EXPECT_FLOAT_EQ(a.wetness_bias, .5f * left);
        EXPECT_FLOAT_EQ(a.wind_strength, 1 - left);
        EXPECT_FLOAT_EQ(a.gust_scale, 1 + left);
        EXPECT_FLOAT_EQ(CategoryWeight(a, Systems::WeatherCategory::Rain), 1 - left);
        EXPECT_EQ(a.tint(1), glm::vec3(1 - left, 1, 1 + left));
        EXPECT_EQ(a.tint(0), glm::vec3(1 + left, 1, 1 - left));
        EXPECT_EQ(a.tint(.5f), glm::vec3(1));
        const auto mix = table.ambient_mix(blend);
        if (left > 0) {
            EXPECT_EQ(mix.at("frogs"), left);
        } else {
            EXPECT_TRUE(mix.empty());
        }
    }
    EXPECT_EQ(table.atmosphere({}), World::BiomeAtmosphere{});
    EXPECT_TRUE(table.ambient_mix({}).empty());
    const auto sharp = Table(env, 0);
    ASSERT_TRUE(sharp.ok());
    EXPECT_EQ(sharp.atmosphere(At(sharp, -.01f)).wind_strength, 0);
    EXPECT_EQ(sharp.atmosphere(At(sharp, 0)).wind_strength, 1);
}

TEST(BiomeEnvironment, CommonSoundsStayAtUnityDuringTheCrossfade) {
    const auto table =
        Table({{"ambient_sounds", {"wind", "owls"}}}, 16, {{"ambient_sounds", {"wind", "frogs"}}});
    ASSERT_TRUE(table.ok());
    const auto mix = table.ambient_mix(At(table, 4));
    ASSERT_EQ(mix.size(), 3u);
    EXPECT_EQ(mix.at("wind"), 1);
    EXPECT_EQ(mix.at("owls"), .25f);
    EXPECT_EQ(mix.at("frogs"), .75f);
}

TEST(BiomeEnvironment, LocalWeatherDrivesWindFogCloudsAndRegionalFilmWithoutFeedback) {
    const auto table = Table(Json::parse(R"({
        "wetness_bias":0.25,"wind_strength":0.5,"gust_scale":2,
        "weather_weights":{"clear":0,"overcast":1.5,"rain":0.5,"snow":2,"fog":0.25}
    })"));
    ASSERT_TRUE(table.ok());
    const auto a = table.atmosphere(At(table, -8));
    using Category = Systems::WeatherCategory;
    const Systems::WeatherSample original{Category::Rain, .8f, .5f, {4, -8}};
    const auto sample = LocalSample(original, a);
    EXPECT_EQ(sample.wind, glm::vec2(3, -6));
    EXPECT_EQ(a.wind(original.wind, 0), glm::vec2(2, -4));
    EXPECT_EQ(a.wind(original.wind, 1), original.wind);
    Systems::SurfaceWeather history;
    history.tick = 9;
    history.global = {.25f, .5f, 0, 0};
    history.regions.fill({.9f, .125f, .25f, .5f});
    const auto w = BuildWeatherRenderState(sample, &history, a);
    EXPECT_FLOAT_EQ(w.rain_intensity, .4f);
    EXPECT_FLOAT_EQ(w.storm_intensity, .25f);
    EXPECT_FLOAT_EQ(w.wind_strength, std::sqrt(45.f) / 13);
    EXPECT_EQ(w.wetness, .75f);
    EXPECT_EQ(w.surface.global.film, .5f);
    for (const auto& region : w.surface.regions)
        EXPECT_EQ(region, (Systems::SurfaceHistory{1, .375f, .25f, .5f}));
    EXPECT_EQ(history.global.film, .25f);
    EXPECT_EQ(history.regions.front().pores, .125f);
    const auto clouds = BuildCloudRenderState(sample, 30, {0, -1, 0}, a);
    EXPECT_FLOAT_EQ(clouds.biome_variation, .25f - (.8f + .25f * .25f) * .5f);
    EXPECT_EQ(CategoryWeight(a, Category::Clear), 0);
    EXPECT_EQ(CategoryWeight(a, Category::Overcast), 1.5f);
    const auto fog = LocalSample({Category::Fog}, a);
    EXPECT_FLOAT_EQ(BuildWeatherRenderState(fog, nullptr, a).fog_density, .1f);
    const auto snow = LocalSample({Category::Snow, .75f}, a);
    EXPECT_EQ(BuildWeatherRenderState(snow, nullptr, a).snow_intensity, 1);

    const auto arid = Table({{"wetness_bias", -1}});
    ASSERT_TRUE(arid.ok());
    const auto dry = arid.atmosphere(At(arid, -8));
    const auto reduced = BuildWeatherRenderState(original, &history, dry);
    EXPECT_EQ(reduced.wetness, 0);
    EXPECT_EQ(reduced.surface.regions.front().film, 0);
    EXPECT_EQ(BuildCloudRenderState(original, 30, {0, -1, 0}, dry).biome_variation, -1);
}

TEST(BiomeEnvironment, EveryFieldChangesIdentityAndSoundSetOrderIsCanonical) {
    const auto base = Table(nullptr);
    ASSERT_TRUE(base.ok());
    const auto changes = Json::parse(R"([
        {"wetness_bias":-0.1},{"wind_strength":0.2},{"gust_scale":1.4},
        {"weather_weights":{"clear":0}},{"weather_weights":{"overcast":0}},
        {"weather_weights":{"rain":0}},{"weather_weights":{"snow":0}},
        {"weather_weights":{"fog":0}},{"day_tint":[1,1,0]},{"night_tint":[1,1,0]},
        {"ambient_sounds":["wind"]},{"ambient_sounds":["rain"]}
    ])");
    std::set<u64> hashes{base.content_hash()};
    for (const auto& change : changes) {
        SCOPED_TRACE(change.dump());
        const auto table = Table(change);
        ASSERT_TRUE(table.ok());
        EXPECT_TRUE(hashes.insert(table.content_hash()).second);
    }
    const auto ordered = Table({{"ambient_sounds", {"wind", "rain"}}});
    const auto reversed = Table({{"ambient_sounds", {"rain", "wind"}}});
    ASSERT_TRUE(ordered.ok() && reversed.ok());
    EXPECT_EQ(ordered.content_hash(), reversed.content_hash());
    EXPECT_NE(ordered.content_hash(), Table({{"ambient_sounds", {"rain"}}}).content_hash());
}

TEST(BiomeEnvironment, InvalidFieldsRefuseTheWholeTable) {
    const auto invalid = Json::parse(R"([
        [],{"wetness_bias":-1.001},{"wetness_bias":1.000000001},{"wind_strength":-0.01},
        {"wind_strength":2.1},{"gust_scale":3},{"gust_scale":false},{"weather_weights":[]},
        {"weather_weights":{"rain":-1}},{"weather_weights":{"clear":2.1}},
        {"weather_weights":{"mist":1}},{"day_tint":[0,1]},{"night_tint":[0,1,2,0]},
        {"day_tint":[0,1,2.1]},{"night_tint":[0,-1,1]},{"day_tint":[0,1,"blue"]},
        {"ambient_sounds":"foo"},{"ambient_sounds":[""]},{"ambient_sounds":[4]},
        {"ambient_sounds":["a","a"]},{"ambient_sounds":["a/b"]},{"ambient_sounds":["1st"]},
        {"ambient_sounds":["a","b","c","d","e","f","g","h","i"]}
    ])");
    for (const auto& change : invalid) {
        SCOPED_TRACE(change.dump());
        const auto table = Table(change);
        EXPECT_FALSE(table.ok());
        EXPECT_TRUE(table.empty());
        EXPECT_FALSE(table.errors().empty());
        EXPECT_EQ(table.content_hash(), 0u);
    }
}

} // namespace
