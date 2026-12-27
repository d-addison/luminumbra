// How a hearth's fire looks: what each state shows, how it fades, and its flicker.
#include "luminumbra_client/app/ComponentPresentation.h"
#include "luminumbra_client/app/HearthDraws.h"
#include "luminumbra_client/app/HearthLook.h"
#include "luminumbra_client/app/HearthSounds.h"
#include "luminumbra_client/audio/WorldSounds.h"
#include "luminumbra_client/rendering/EffectAnchors.h"
#include "luminumbra_common/game/ItemCatalogue.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <entt/entt.hpp>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace Luminumbra::Client::App;
using Luminumbra::Components::FuelBedState;
using Luminumbra::Rendering::EffectAnchorSet;
using Luminumbra::Rendering::LightAndEffectRequest;
using Luminumbra::Rendering::StaticDrawSnapshot;
using luminumbra::sim::FuelBedEnvironment;
using luminumbra::sim::FuelBedReadings;
using Luminumbra::world::Hearth;
using Luminumbra::world::HearthAction;
using Luminumbra::world::Hearths;
using Luminumbra::world::HearthWeatherSpan;

constexpr FuelBedEnvironment kDry{};
constexpr FuelBedEnvironment kDownpour{.rain_milli = 1000, .sky_open_milli = 1000};

FuelBedReadings Burning(std::uint32_t heat, std::uint32_t logs) {
    return {.state = FuelBedState::Burning, .heat_milli = heat, .burning_logs = logs};
}

void Pass(Hearth& hearth, std::uint32_t rain_milli, std::uint64_t ticks) {
    const HearthWeatherSpan span{.rain_milli = rain_milli, .ticks = ticks};
    Hearths::Advance(hearth, std::span(&span, 1));
}

Hearth Lit(std::size_t logs, const glm::vec3& at = glm::vec3(0.0f)) {
    Hearths hearths;
    EXPECT_TRUE(hearths.Place(at, 1000, logs).ok());
    Hearth hearth = *hearths.Find(1);
    for (std::size_t i = 0; i < logs; ++i)
        EXPECT_TRUE(Hearths::Apply(hearth, HearthAction::Add).ok());
    EXPECT_TRUE(Hearths::Apply(hearth, HearthAction::Light).ok());
    return hearth;
}

std::vector<LightAndEffectRequest> LightsOf(const HearthLooks& looks) {
    std::vector<LightAndEffectRequest> lights;
    looks.OfferLights(lights);
    return lights;
}

std::set<std::string> EffectsOf(const HearthLooks& looks) {
    EffectAnchorSet set;
    looks.OfferEffects(set);
    std::set<std::string> files;
    for (const auto& anchor : set.select(glm::vec3(0.0f)))
        files.insert(anchor.emitter);
    return files;
}

TEST(HearthLookTest, AColdOrWetHearthShowsNothing) {
    for (const auto state :
         {FuelBedState::Cold, FuelBedState::Laid, FuelBedState::Wet, FuelBedState::BurntOut})
        EXPECT_EQ(LookOf({.state = state}, kDownpour), FireLook{});
}

TEST(HearthLookTest, MoreHeatIsABiggerBrighterFire) {
    const auto small = LookOf(Burning(400, 1), kDry);
    const auto full = LookOf(Burning(1000, 4), kDry);
    EXPECT_GT(small.flame, 0.0f);
    EXPECT_GT(full.flame, small.flame);
    EXPECT_GT(full.light, small.light);
    EXPECT_FLOAT_EQ(FireLightRadius(full), 7.0f);
    EXPECT_LT(FireLightRadius(small), 6.0f);
    EXPECT_EQ(full.steam, 0.0f);

    const auto embers = LookOf({.state = FuelBedState::Embers, .ember_milli = 1000}, kDry);
    EXPECT_EQ(embers.flame, 0.0f);
    EXPECT_GT(embers.light, 0.0f);
    EXPECT_LT(embers.light, small.light);
    EXPECT_FLOAT_EQ(FireLightRadius(embers), 1.5f);
}

TEST(HearthLookTest, RainLowersTheFlameAndSteamsUnlessSheltered) {
    const auto dry = LookOf(Burning(1000, 4), kDry);
    const auto rain = LookOf(Burning(1000, 4), kDownpour);
    EXPECT_LT(rain.flame, dry.flame);
    EXPECT_LT(rain.light, dry.light);
    EXPECT_GT(rain.steam, 0.5f);
    EXPECT_GT(rain.smoke, dry.smoke);
    EXPECT_EQ(LookOf(Burning(1000, 4), {.rain_milli = 1000, .sky_open_milli = 0}), dry);
}

TEST(HearthLookTest, FlickerStaysGentleAndDoesNotRepeat) {
    constexpr std::uint64_t kMinute = 1800;
    for (const std::uint32_t id : {1u, 7u, 64u}) {
        std::vector<float> levels;
        for (std::uint64_t tick = 0; tick < 3 * kMinute; ++tick) {
            levels.push_back(FireFlicker(id, tick, 1.0f, false));
            ASSERT_GE(levels.back(), 0.7f);
            ASSERT_LE(levels.back(), 1.0f);
        }
        // Slow: at most four turns a second, down and up again for each dip.
        for (std::size_t start = 0; start + 30 < levels.size(); start += 30) {
            int turns = 0;
            for (std::size_t i = start + 1; i < start + 30; ++i)
                turns += (levels[i] - levels[i - 1]) * (levels[i + 1] - levels[i]) < 0.0f;
            ASSERT_LE(turns, 5) << start;
        }
        // No lag within a minute lines the light up with itself.
        for (std::size_t lag = 15; lag <= kMinute; ++lag) {
            float worst = 0.0f;
            for (std::size_t i = 0; i < kMinute; ++i)
                worst = std::max(worst, std::abs(levels[i] - levels[i + lag]));
            ASSERT_GT(worst, 0.02f) << lag;
        }
    }
    EXPECT_NE(FireFlicker(1, 1000, 0.0f, false), FireFlicker(2, 1000, 0.0f, false));
}

TEST(HearthLookTest, WindDeepensTheFlickerAndTheSettingSteadiesIt) {
    const auto range = [](float wind, bool steady) {
        float low = 1.0f, high = 0.0f;
        for (std::uint64_t tick = 0; tick < 1800; ++tick) {
            const float level = FireFlicker(3, tick, wind, steady);
            low = std::min(low, level);
            high = std::max(high, level);
        }
        return high - low;
    };
    EXPECT_GT(range(1.0f, false), range(0.0f, false) + 0.03f);
    EXPECT_LE(range(1.0f, true), 0.051f);
    // Steady means no dips at all: neighbouring ticks barely differ.
    for (std::uint64_t tick = 0; tick < 1800; ++tick)
        ASSERT_LT(std::abs(FireFlicker(3, tick, 1.0f, true) - FireFlicker(3, tick + 1, 1.0f, true)),
                  0.002f);
}

TEST(HearthLookTest, TheLightSwaysSlowlyAndTheSettingKeepsItStill) {
    for (const std::uint32_t id : {1u, 7u, 64u}) {
        float widest = 0.0f;
        for (std::uint64_t tick = 0; tick < 5400; ++tick) {
            const glm::vec3 now = FireSway(id, tick, false);
            widest = std::max(widest, glm::length(now));
            ASSERT_LE(glm::length(now), 0.04f) << tick;
            // Under a millimetre and a half from one tick to the next, and no sudden turns.
            const glm::vec3 step = FireSway(id, tick + 1, false) - now;
            const glm::vec3 next = FireSway(id, tick + 2, false) - now - step;
            ASSERT_LT(glm::length(step), 0.0015f) << tick;
            ASSERT_LT(glm::length(next - step), 0.0001f) << tick;
            ASSERT_EQ(FireSway(id, tick, true), glm::vec3(0.0f));
        }
        EXPECT_GT(widest, 0.025f);
    }

    const Hearth hearth = Lit(4);
    HearthLooks looks;
    looks.Update({&hearth, 1}, 100, glm::vec3(0.0f), true);
    const auto still = LightsOf(looks).at(0).position;
    looks.Update({&hearth, 1}, 100, glm::vec3(0.0f), false);
    const auto swayed = LightsOf(looks).at(0).position;
    const glm::vec3 sway = FireSway(hearth.id, 100, false);
    EXPECT_NEAR(swayed[0] - still[0], sway.x, 1e-6f);
    EXPECT_NEAR(swayed[1] - still[1], sway.y, 1e-6f);
    EXPECT_NEAR(swayed[2] - still[2], sway.z, 1e-6f);
}

TEST(HearthLookTest, ALitHearthOffersItsPartsAndOneWarmLight) {
    const Hearth hearth = Lit(4, {2.0f, 1.0f, 3.0f});
    HearthLooks looks;
    looks.Update({&hearth, 1}, 100, glm::vec3(0.0f), true);
    EXPECT_EQ(EffectsOf(looks),
              (std::set<std::string>{"fire_flame.json", "fire_smoke.json", "fire_sparks.json"}));
    const auto lights = LightsOf(looks);
    ASSERT_EQ(lights.size(), 1u);
    EXPECT_FLOAT_EQ(lights[0].position[0], 2.0f);
    EXPECT_GT(lights[0].position[1], 1.0f);
    EXPECT_FLOAT_EQ(lights[0].position[2], 3.0f);
    EXPECT_GT(lights[0].color[0], lights[0].color[1]);
    EXPECT_GT(lights[0].color[1], lights[0].color[2]);
    EXPECT_LE(lights[0].radius_m, 7.0f);
    EXPECT_TRUE(lights[0].casts_shadow);
    EXPECT_EQ(lights[0].source_id, hearth.id);

    looks.Update({}, 101, glm::vec3(0.0f), true);
    EXPECT_TRUE(EffectsOf(looks).empty());
    EXPECT_TRUE(LightsOf(looks).empty());
}

TEST(HearthLookTest, TheAdapterOffersTheLightsOfHearths) {
    HearthLooks looks;
    looks.Update(std::vector{Lit(4)}, 1, glm::vec3(0.0f), false);
    const auto adapter = looks.Presentation();
    EXPECT_EQ(adapter.component, Hearths::kComponent);
    ASSERT_NE(adapter.lights, nullptr);
    std::vector<LightAndEffectRequest> lights;
    adapter.lights(adapter.state, {}, lights);
    EXPECT_EQ(lights.size(), 1u);
}

TEST(HearthLookTest, RainingOutFadesAndLeavesACloudOfSteam) {
    Hearth hearth = Lit(1);
    HearthLooks looks;
    looks.Update({&hearth, 1}, 0, glm::vec3(0.0f), true);
    const float before = LightsOf(looks).at(0).intensity;
    while (Hearths::Rules().Read(hearth.bed).state == FuelBedState::Burning)
        Pass(hearth, 1000, 30);
    ASSERT_EQ(Hearths::Rules().Read(hearth.bed).state, FuelBedState::Wet);

    looks.Update({&hearth, 1}, 1, glm::vec3(0.0f), true);
    EXPECT_TRUE(EffectsOf(looks).contains("fire_steam.json"));
    const auto fading = LightsOf(looks);
    ASSERT_EQ(fading.size(), 1u) << "The light went out in one frame";
    EXPECT_LT(fading[0].intensity, before);

    for (std::uint64_t tick = 2; tick < 1000; ++tick)
        looks.Update({&hearth, 1}, tick, glm::vec3(0.0f), true);
    EXPECT_TRUE(EffectsOf(looks).empty());
    EXPECT_TRUE(LightsOf(looks).empty());
}

TEST(HearthLookTest, PauseHoldsTheLightAndALoadShowsTheStateAtOnce) {
    Hearth hearth = Lit(2);
    HearthLooks looks;
    looks.Update({&hearth, 1}, 50, glm::vec3(0.0f), false);
    const auto shown = LightsOf(looks);
    looks.Update({&hearth, 1}, 50, glm::vec3(0.0f), false);
    EXPECT_EQ(LightsOf(looks), shown);

    ASSERT_TRUE(Hearths::Apply(hearth, HearthAction::PutOut).ok());
    looks.Update({&hearth, 1}, 10, glm::vec3(0.0f), false); // an older save
    EXPECT_FALSE(EffectsOf(looks).contains("fire_flame.json"));
}

TEST(HearthLookTest, OnlyTheNearestFiresGiveLight) {
    const Hearth lit = Lit(1);
    std::vector<Hearth> hearths;
    for (std::uint32_t id = 1; id <= 12; ++id) {
        hearths.push_back(lit);
        hearths.back().id = id;
        hearths.back().position_mm = {static_cast<std::int32_t>(13 - id) * 6000, 0, 0};
    }
    HearthLooks looks;
    looks.Update(hearths, 1, glm::vec3(0.0f), true);
    const auto lights = LightsOf(looks);
    ASSERT_EQ(lights.size(), HearthLooks::kMaxLights);
    EXPECT_EQ(lights.front().source_id, 12u);
    EXPECT_EQ(lights.back().source_id, 5u);
}

TEST(HearthLookTest, OnlyTheWindPushesTheEffectsSideways) {
    for (const char* name : {"fire_flame", "fire_sparks", "fire_smoke", "fire_steam"}) {
        std::ifstream file(std::string(LUMINUMBRA_SOURCE_ROOT) + "/data/common/particles/" + name +
                           ".json");
        ASSERT_TRUE(file) << name;
        const auto emitter = nlohmann::json::parse(file);
        EXPECT_GT(emitter.at("wind_response").get<float>(), 0.0f) << name;
        EXPECT_EQ(emitter.at("base_velocity").at(0), 0.0) << name;
        EXPECT_EQ(emitter.at("base_velocity").at(2), 0.0) << name;
    }
}

const Luminumbra::Rendering::StaticDraw* Node(const StaticDrawSnapshot& draws,
                                              const std::string& node) {
    const auto found = std::ranges::find_if(
        draws.draws, [&](const auto& draw) { return draw.key.node_id == node; });
    return found == draws.draws.end() ? nullptr : &*found;
}

TEST(HearthDrawsTest, ShapesFollowTheWoodAndTheFire) {
    Hearths hearths;
    ASSERT_TRUE(hearths.Place({5.0f, 2.0f, -4.0f}, 1000, 3).ok());
    HearthDraws draws;
    const auto cold = draws.Frame(hearths.All(), glm::vec3(0.0f));
    ASSERT_TRUE(cold);
    EXPECT_FALSE(Node(*cold, "slot_0"));
    EXPECT_TRUE(Node(*cold, "pile_2"));
    EXPECT_FALSE(Node(*cold, "pile_3"));
    EXPECT_EQ(draws.Frame(hearths.All(), glm::vec3(1.0f)), cold) << "Nothing changed";

    ASSERT_TRUE(hearths.Add(1).ok());
    ASSERT_TRUE(hearths.Light(1).ok());
    const auto lit = draws.Frame(hearths.All(), glm::vec3(0.0f));
    ASSERT_NE(lit, cold);
    ASSERT_TRUE(Node(*lit, "slot_0"));
    EXPECT_FALSE(Node(*lit, "pile_2"));
    EXPECT_GT(Node(*lit, "slot_0")->material->emissive[0], 0.0);
    EXPECT_GT(Node(*lit, "ash")->material->emissive[0], 0.0);
    EXPECT_EQ(Node(*cold, "ash")->material->emissive[0], 0.0);

    for (const auto& draw : lit->draws) {
        EXPECT_NEAR(draw.world_bounds.minimum[0], 5.0, 2.0) << draw.key.node_id;
        EXPECT_NEAR(draw.world_bounds.minimum[1], 2.0, 0.5) << draw.key.node_id;
        EXPECT_NEAR(draw.world_bounds.maximum[2], -4.0, 1.0) << draw.key.node_id;
        for (std::size_t i = 0; i < draw.mesh->indices.size(); i += 3) {
            const auto point = [&](std::size_t k) {
                const auto& p = draw.mesh->vertices[draw.mesh->indices[i + k]].position;
                return glm::vec3(p[0], p[1], p[2]);
            };
            const auto& n = draw.mesh->vertices[draw.mesh->indices[i]].normal;
            const auto face = glm::cross(point(1) - point(0), point(2) - point(0));
            ASSERT_GT(glm::dot(face, glm::vec3(n[0], n[1], n[2])), 0.0f) << draw.key.node_id;
        }
    }
    EXPECT_FALSE(draws.Frame(hearths.All(), glm::vec3(500.0f, 0.0f, 0.0f)));
}

TEST(HearthDrawsTest, TheWorldIsCopiedOnlyWhenSomethingChanged) {
    const auto world = std::make_shared<const StaticDrawSnapshot>(
        StaticDrawSnapshot{.revision = 9, .draws = {{}, {}}});
    HearthDraws draws;
    EXPECT_EQ(draws.AddTo(world), world);

    Hearths hearths;
    ASSERT_TRUE(hearths.Place({}, 1000, 2).ok());
    const auto own = draws.Frame(hearths.All(), glm::vec3(0.0f));
    EXPECT_EQ(draws.AddTo(nullptr), own);
    const auto both = draws.AddTo(world);
    EXPECT_EQ(both->draws.size(), 2 + own->draws.size());
    EXPECT_EQ(draws.AddTo(world), both);

    ASSERT_TRUE(hearths.Add(1).ok());
    draws.Frame(hearths.All(), glm::vec3(0.0f));
    EXPECT_NE(draws.AddTo(world), both);
}

TEST(HearthSoundsTest, TheSoundFollowsTheBed) {
    using Luminumbra::Client::Audio::FirePhase;
    const auto heard = [](const Hearth& hearth) {
        const auto fires = HearthFires(std::span(&hearth, 1));
        EXPECT_EQ(fires.size(), 1u);
        return fires.front();
    };
    Hearth hearth = Lit(2, {2.0f, 1.0f, 3.0f});
    auto fire = heard(hearth);
    EXPECT_EQ(fire.key, 1u);
    EXPECT_EQ(fire.position, glm::vec3(2.0f, 1.0f, 3.0f));
    EXPECT_EQ(fire.phase, FirePhase::Burning);
    EXPECT_GT(fire.fuel, 0.0f);
    EXPECT_GT(fire.heat, 0.0f);

    Hearth stamped = hearth;
    ASSERT_TRUE(Hearths::Apply(stamped, HearthAction::PutOut).ok());
    EXPECT_EQ(heard(stamped).phase, FirePhase::Unburnt) << "put out, not burnt down";

    for (int i = 0; i < 10'000 && heard(hearth).phase == FirePhase::Burning; ++i)
        Pass(hearth, 0, 600);
    fire = heard(hearth);
    EXPECT_EQ(fire.phase, FirePhase::Burnt);
    EXPECT_GT(fire.embers, 0.0f);
}

std::shared_ptr<const luminumbra::game::ItemCatalogue> ShippedItems() {
    std::string error;
    auto items = luminumbra::game::ItemCatalogue::Installed(LUMINUMBRA_SOURCE_ROOT, error);
    if (!items)
        throw std::runtime_error("Items: " + error);
    return items;
}

TEST(HearthDrawsTest, FoodOnTheFireIsDrawnRawDoneAndBurnt) {
    const auto items = ShippedItems();
    const auto fish = luminumbra::game::ItemTypeId("raw-fish");
    const glm::vec3 at{5.0f, 2.0f, -4.0f};
    Hearths hearths;
    hearths.SetItems(items);
    ASSERT_TRUE(hearths.Place(at, 1000, 3).ok());
    ASSERT_TRUE(hearths.Add(1).ok());
    ASSERT_TRUE(hearths.Add(1).ok());
    ASSERT_TRUE(hearths.Light(1).ok());
    std::uint64_t tick = 0;
    const auto pass = [&](std::uint64_t seconds) {
        for (std::uint64_t i = 0; i < seconds * 30; ++i)
            hearths.AdvanceTo(++tick, [](const glm::vec3&) { return HearthWeatherSpan{}; });
    };
    pass(1);
    HearthDraws draws;
    const auto bare = draws.Frame(hearths.All(), glm::vec3(0.0f), items.get());
    ASSERT_TRUE(bare);
    EXPECT_FALSE(Node(*bare, "rig_bar")) << "no rig without food";

    ASSERT_TRUE(hearths.Give(1, at, fish, items->FindByType(fish)->NewState(tick), tick, 0).ok());
    const auto raw = draws.Frame(hearths.All(), glm::vec3(0.0f), items.get());
    ASSERT_NE(raw, bare);
    ASSERT_TRUE(Node(*raw, "rig_bar"));
    ASSERT_TRUE(Node(*raw, "cook_0_0"));
    const auto rawColour = Node(*raw, "cook_0_0")->material->base_color;
    EXPECT_EQ(draws.Frame(hearths.All(), glm::vec3(0.0f), items.get()), raw) << "nothing changed";

    pass(100); // more than the 90 s that the fish needs, less than the 150 s that burn it
    const auto done = draws.Frame(hearths.All(), glm::vec3(0.0f), items.get());
    ASSERT_NE(done, raw);
    const auto doneColour = Node(*done, "cook_0_0")->material->base_color;
    EXPECT_NE(doneColour, rawColour);

    pass(60);
    const auto burnt = draws.Frame(hearths.All(), glm::vec3(0.0f), items.get());
    ASSERT_NE(burnt, done);
    const auto burntColour = Node(*burnt, "cook_0_0")->material->base_color;
    EXPECT_NE(burntColour, doneColour);
    EXPECT_NE(burntColour, rawColour);
    for (const auto& draw : burnt->draws) {
        EXPECT_NEAR(draw.world_bounds.minimum[0], 5.0, 2.0) << draw.key.node_id;
        EXPECT_NEAR(draw.world_bounds.minimum[1], 2.0, 0.6) << draw.key.node_id;
    }
    // Without the catalogue nothing says how far the food has cooked.
    HearthDraws blind;
    const auto unknown = blind.Frame(hearths.All(), glm::vec3(0.0f));
    ASSERT_TRUE(Node(*unknown, "cook_0_0"));
    EXPECT_EQ(Node(*unknown, "cook_0_0")->material->base_color, rawColour);
}

TEST(HearthDrawsTest, ThePotAndTheEmbersShowTheirFood) {
    const auto items = ShippedItems();
    const auto root = luminumbra::game::ItemTypeId("wild-root");
    const auto fish = luminumbra::game::ItemTypeId("raw-fish");
    const glm::vec3 at{0.0f, 0.0f, 0.0f};
    Hearths hearths;
    hearths.SetItems(items);
    ASSERT_TRUE(hearths.Place(at, 1000, 3).ok());
    ASSERT_TRUE(hearths.Add(1).ok());
    ASSERT_TRUE(hearths.Light(1).ok());
    hearths.AdvanceTo(1, [](const glm::vec3&) { return HearthWeatherSpan{}; });
    ASSERT_TRUE(hearths.Give(1, at, root, items->FindByType(root)->NewState(1), 1, 1).ok());
    ASSERT_TRUE(hearths.Give(1, at, fish, items->FindByType(fish)->NewState(1), 1, 2).ok());
    HearthDraws draws;
    const auto shown = draws.Frame(hearths.All(), glm::vec3(0.0f), items.get());
    ASSERT_TRUE(shown);
    EXPECT_TRUE(Node(*shown, "cook_1_0")) << "a root lies in the embers";
    EXPECT_TRUE(Node(*shown, "cook_2_pot")) << "the fish waits in a pot";
    EXPECT_TRUE(Node(*shown, "cook_2_0"));
    EXPECT_TRUE(Node(*shown, "rig_bar")) << "the pot hangs from the rig";
    EXPECT_FALSE(Node(*shown, "cook_0_0")) << "nothing hangs on the spit";
}

TEST(HearthSoundsTest, TheWeatherAtTheBedIsHeardAsTheHostMeasuredIt) {
    const auto heard =
        [](Hearth hearth, std::uint32_t rain, std::uint32_t sky, std::uint32_t wind) {
            hearth.weather = {.rain_milli = rain, .sky_open_milli = sky, .wind_cm_s = wind};
            const auto fires = HearthFires(std::span(&hearth, 1));
            EXPECT_EQ(fires.size(), 1u);
            EXPECT_TRUE(fires.front().weathered) << "nobody samples the weather for it again";
            return fires.front();
        };
    const Hearth hearth = Lit(2);
    const auto dry = heard(hearth, 0, 1000, 0);
    const auto open = heard(hearth, 800, 1000, 400);
    const auto roofed = heard(hearth, 800, 0, 400);
    const auto partly = heard(hearth, 800, 250, 0);
    EXPECT_FLOAT_EQ(open.moisture, 0.8f);
    EXPECT_FLOAT_EQ(partly.moisture, 0.2f) << "rain through the open share of the sky only";
    EXPECT_FLOAT_EQ(roofed.moisture, dry.moisture) << "a roof keeps the rain off whatever falls";
    EXPECT_FLOAT_EQ(open.wind_mps, 4.0f);
}

} // namespace
