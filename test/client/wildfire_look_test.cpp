// How burning plants look: flames and light by size, rain, distance and the caps.
#include "luminumbra_client/app/WildfireLook.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <set>
#include <vector>

namespace {

using namespace Luminumbra::Components;
using Luminumbra::Client::App::LookOf;
using Luminumbra::Client::App::WildfireLooks;
using Luminumbra::Rendering::LightAndEffectRequest;

entt::entity BurningPlant(entt::registry& world, std::uint64_t id, float x) {
    const auto plant = world.create();
    world.emplace<SimulationIdentityComponent>(plant, id);
    world.emplace<PlantTag>(plant);
    world.emplace<PlantGenomeComponent>(plant);
    world.emplace<PlantGrowthComponent>(plant).stage =
        static_cast<std::uint8_t>(PlantStage::Fruiting);
    world.emplace<TransformComponent>(plant).position = {x, 0.0f, 0.0f};
    auto& fuel = world.emplace<CombustibleComponent>(plant);
    fuel.set_state(BurnState::Burning);
    fuel.burn_ticks_remaining = 100;
    return plant;
}

std::vector<LightAndEffectRequest>
Lights(WildfireLooks& looks, const entt::registry& world, std::uint64_t tick) {
    looks.Update(world, tick, glm::vec3(0.0f), 0.0f, 0.0f, true);
    std::vector<LightAndEffectRequest> lights;
    WildfireLooks::Lights(&looks, world, lights);
    return lights;
}

TEST(WildfireLookTest, OnlyABurningPlantGivesLightAndItEndsWithTheFire) {
    entt::registry world;
    WildfireLooks looks;
    EXPECT_TRUE(Lights(looks, world, 1).empty());
    const auto plant = BurningPlant(world, 7, 3.0f);
    const auto caught = Lights(looks, world, 11);
    const auto grown = Lights(looks, world, 60);
    ASSERT_EQ(grown.size(), 1u);
    EXPECT_FLOAT_EQ(grown[0].position[0], 3.0f);
    EXPECT_TRUE(caught.empty() || caught[0].intensity < grown[0].intensity)
        << "A new fire must grow in, not flash";
    world.get<CombustibleComponent>(plant).set_state(BurnState::Burnt);
    EXPECT_TRUE(Lights(looks, world, 61).empty());
}

TEST(WildfireLookTest, RainDampensTheFlameAndSizeFeedsIt) {
    const Luminumbra::world::WildFire small{.id = 1, .heat_milli = 300};
    const Luminumbra::world::WildFire big{.id = 1, .heat_milli = 1'000};
    EXPECT_GT(LookOf(big, 0.0f).flame, LookOf(small, 0.0f).flame);
    EXPECT_LT(LookOf(big, 1.0f).flame, LookOf(big, 0.0f).flame);
    EXPECT_GT(LookOf(big, 1.0f).smoke, LookOf(big, 0.0f).smoke);
    EXPECT_EQ(LookOf(big, 0.0f).steam, 0.0f);
}

TEST(WildfireLookTest, TheNearestFiresKeepTheLights) {
    entt::registry world;
    WildfireLooks looks;
    for (std::uint64_t id = 1; id <= 40; ++id)
        BurningPlant(world, id, static_cast<float>(41 - id));
    BurningPlant(world, 100, 500.0f);
    const auto lights = Lights(looks, world, 1);
    ASSERT_EQ(lights.size(), WildfireLooks::kMaxLights);
    std::set<std::uint32_t> ids;
    for (const auto& light : lights) {
        EXPECT_LE(light.position[0], static_cast<float>(WildfireLooks::kMaxLights));
        ids.insert(light.source_id);
    }
    EXPECT_EQ(ids.size(), lights.size());
}

} // namespace
