// Birds, insects, frogs and cave drips, and the hits and drags of loose props.
//
// Red: birds sing in a storm or a cave, a drip follows the listener or ticks like a
// clock, or a prop that only rests is heard.

#include "audio/PropIslandSounds.h"
#include "audio/WildSounds.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;
namespace Systems = Luminumbra::Systems;

namespace {

constexpr glm::vec3 kTree{4.0f, 0.0f, 3.0f};

float Strength(const WildPlace& place, std::string_view event) {
    float strongest = 0.0f;
    for (const auto& sound : WildlifeSounds(place))
        if (sound.event == event)
            strongest = std::max(
                strongest,
                sound.state.parameters[static_cast<std::size_t>(SoundParameter::Intensity)]);
    return strongest;
}

} // namespace

TEST(WildSounds, BirdsFollowTheSunAndInsectsTheDark) {
    const WildPlace dawn{.sun_height = 0.08f, .tree = kTree, .shore = kTree};
    auto noon = dawn;
    noon.sun_height = 0.9f;
    auto night = dawn;
    night.sun_height = -0.5f;
    EXPECT_FLOAT_EQ(Strength(dawn, "birds_dawn"), 1.0f);
    EXPECT_LT(Strength(noon, "birds_dawn"), 0.5f);
    EXPECT_GT(Strength(noon, "birds_dawn"), 0.0f);
    EXPECT_EQ(Strength(night, "birds_dawn"), 0.0f);
    EXPECT_EQ(Strength(noon, "insects_night"), 0.0f);
    EXPECT_FLOAT_EQ(Strength(night, "insects_night"), 1.0f);
    EXPECT_EQ(Strength(noon, "frogs_night"), 0.0f);
    EXPECT_FLOAT_EQ(Strength(night, "frogs_night"), 1.0f);
}

TEST(WildSounds, StormCavesWaterAndBareGroundAreSilent) {
    const WildPlace dawn{.sun_height = 0.08f, .tree = kTree};
    auto place = dawn;
    place.weather.precipitation = 0.8f;
    EXPECT_TRUE(WildlifeSounds(place).empty());
    place = dawn;
    place.weather.wind_mps = {18.0f, 0.0f};
    EXPECT_TRUE(WildlifeSounds(place).empty());
    place = dawn;
    place.openness = 0.0f;
    EXPECT_TRUE(WildlifeSounds(place).empty());
    // On the way in they grow duller first, and none of them is gone at once.
    place.openness = 0.4f;
    ASSERT_FALSE(WildlifeSounds(place).empty());
    EXPECT_NEAR(WildlifeSounds(place)[0].state.parameters[3], 0.5f, 0.01f);
    place = dawn;
    place.underwater = true;
    EXPECT_TRUE(WildlifeSounds(place).empty());
    place = dawn;
    place.tree.reset();
    EXPECT_TRUE(WildlifeSounds(place).empty());
}

TEST(WildSounds, WinterPursuitAndAnApproachingStormQuietTheNight) {
    WildPlace night{.sun_height = -0.5f, .tree = kTree, .shore = kTree};
    ASSERT_FALSE(WildlifeSounds(night).empty());
    night.season = -1;
    EXPECT_TRUE(WildlifeSounds(night).empty());
    night.season = 1;
    night.danger = true;
    EXPECT_TRUE(WildlifeSounds(night).empty());
    night.danger = false;
    night.weather.storm = 0.9f;
    EXPECT_TRUE(WildlifeSounds(night).empty());
    night.weather.storm = 0;
    EXPECT_FALSE(WildlifeSounds(night).empty());
}

TEST(WildSounds, DripsFallAtFixedPlacesUnevenly) {
    CaveDrips drips;
    WildPlace cave{.listener = {1.0f, -20.0f, 1.0f}, .openness = 0.05f, .underground = true};
    std::map<std::pair<float, float>, std::vector<double>> falls;
    std::set<std::uint64_t> ids;
    for (int i = 0; i < 12'000; ++i) {
        // Walking about does not move a place that drips.
        cave.listener.x = 1.0f + 0.5f * static_cast<float>(i % 3);
        for (const auto& drop : drips.Frame(cave, 0.01f)) {
            falls[{drop.state.position.x, drop.state.position.z}].push_back(i * 0.01);
            EXPECT_TRUE(ids.insert(drop.event_id).second);
        }
    }
    EXPECT_GE(falls.size(), 5u);
    EXPECT_LE(falls.size(), 30u);
    for (const auto& [at, times] : falls) {
        std::set<long> gaps;
        for (std::size_t i = 1; i < times.size(); ++i) {
            EXPECT_GT(times[i] - times[i - 1], 1.0);
            gaps.insert(std::lround((times[i] - times[i - 1]) * 100.0));
        }
        EXPECT_GT(gaps.size(), 3u);
    }
    cave.openness = 0.9f;
    EXPECT_TRUE(drips.Frame(cave, 30.0f).empty());
    cave.openness = 0.0f;
    cave.underground = false; // A house is enclosed too.
    EXPECT_TRUE(drips.Frame(cave, 30.0f).empty());
}

namespace {

Systems::PropScene Yard() {
    Systems::PropScene scene;
    scene.floor_material_id = "stone";
    Systems::PropBody crate;
    crate.id = 7;
    crate.mass_g = 10'000;
    crate.solids.emplace_back().material_id = "wood";
    Systems::PropBody bucket = crate;
    bucket.id = 9;
    bucket.mass_g = 1'000;
    bucket.solids[0].material_id = "metal";
    scene.bodies = {crate, bucket};
    return scene;
}

Systems::PropStep Touch(std::uint64_t first, std::uint64_t second, bool onset) {
    Systems::PropStep step;
    step.tick = 30;
    Systems::PropContact contact{.first = first, .second = second, .onset = onset};
    contact.point_mm = {1'000, 0, 2'000};
    contact.normal_y_milli = 1'000;
    step.contacts = {contact, contact}; // Two points of one touch.
    return step;
}

PropSpeeds All(glm::vec3 speed) {
    return [speed](std::uint64_t) {
        return speed;
    };
}

} // namespace

TEST(PropIslandSounds, AFallingCrateStrikesTheFloorOnce) {
    PropIslandSounds props;
    const auto sounds = props.Step(Yard(),
                                   Touch(0, 7, true),
                                   {10.0f, 5.0f, 0.0f},
                                   All({0.0f, -4.0f, 0.0f}),
                                   All(glm::vec3(0.0f)));
    ASSERT_EQ(sounds.size(), 2u);
    std::set<std::string> materials;
    std::set<std::uint64_t> ids;
    for (const auto& sound : sounds) {
        materials.insert(std::string(sound.material));
        ids.insert(sound.event_id);
        EXPECT_EQ(sound.contact, SurfaceContact::Impact);
        EXPECT_EQ(sound.state.position, glm::vec3(11.0f, 5.0f, 2.0f));
    }
    EXPECT_EQ(materials, (std::set<std::string>{"stone", "wood"}));
    EXPECT_EQ(ids.size(), 2u);
    EXPECT_TRUE(props.Drags().empty());
}

TEST(PropIslandSounds, EachIslandHitsTheActualWetFloorAtTheContact) {
    PropIslandSounds props;
    const auto hit = [&](std::uint64_t serial) {
        return props.Step(
            Yard(),
            Touch(0, 7, true),
            {10, 5, 0},
            All({0, -4, 0}),
            All({0, 0, 0}),
            [](const glm::vec3& at) {
                EXPECT_EQ(at, glm::vec3(11, 5, 2));
                return GroundSurface{"sand", 0.75f, true};
            },
            serial);
    };
    const auto first = hit(1);
    const auto again = hit(2);
    ASSERT_EQ(first.size(), 3u);
    ASSERT_EQ(again.size(), first.size());
    EXPECT_NE(first.front().event_id, again.front().event_id);
    EXPECT_EQ(first.back().event, "structure_strain");
    std::set<std::string> materials;
    for (const auto& sound : first) {
        EXPECT_FLOAT_EQ(sound.state.parameters[static_cast<std::size_t>(SoundParameter::Wetness)],
                        0.75f);
        if (sound.contact == SurfaceContact::Impact)
            materials.insert(sound.material);
    }
    EXPECT_EQ(materials, (std::set<std::string>{"sand", "wood"}));
}

TEST(PropIslandSounds, ABoulderSoundsLikeItself) {
    auto scene = Yard();
    scene.floor_material_id = "soil";
    scene.obstacles.emplace_back().material_id = "stone";
    auto touch = Touch(0, 7, true);
    for (auto& contact : touch.contacts)
        contact.first_solid = 1;
    PropIslandSounds props;
    std::set<std::string> materials;
    for (const auto& sound :
         props.Step(scene, touch, {}, All({0.0f, -4.0f, 0.0f}), All(glm::vec3(0.0f))))
        materials.insert(std::string(sound.material));
    EXPECT_EQ(materials, (std::set<std::string>{"stone", "wood"}));
}

TEST(PropIslandSounds, RestingIsSilentAndDraggingLasts) {
    PropIslandSounds props;
    const auto still = All(glm::vec3(0.0f));
    EXPECT_TRUE(props.Step(Yard(), Touch(0, 7, false), {}, still, still).empty());
    EXPECT_TRUE(props.Drags().empty());
    // Settling back by a hair is no hit.
    EXPECT_TRUE(
        props.Step(Yard(), Touch(0, 7, true), {}, All({0.0f, -0.05f, 0.0f}), still).empty());

    const auto pulled = All({1.0f, 0.0f, 0.0f});
    EXPECT_TRUE(props.Step(Yard(), Touch(0, 7, false), {}, pulled, pulled).empty());
    ASSERT_EQ(props.Drags().size(), 1u);
    EXPECT_EQ(props.Drags()[0].material, "wood");
    EXPECT_EQ(props.Drags()[0].contact, SurfaceContact::Scrape);
    const auto key = props.Drags()[0].sustain;
    EXPECT_NE(key, 0u);
    static_cast<void>(props.Step(Yard(), Touch(0, 7, false), {}, pulled, pulled));
    EXPECT_EQ(props.Drags()[0].sustain, key);
    static_cast<void>(props.Step(Yard(), Touch(0, 7, false), {}, still, still));
    EXPECT_TRUE(props.Drags().empty());
}

TEST(PropIslandSounds, ASlidingContactRollsThenComesToRest) {
    auto scene = Yard();
    auto& prop = scene.bodies.front();
    prop.position = {1, 1, 2};
    const auto contact = Touch(0, prop.id, false);
    const auto moving = All({2, 0, 0});
    PropIslandSounds props;
    EXPECT_TRUE(props.Step(scene, contact, {}, moving, moving).empty());
    ASSERT_EQ(props.Drags().size(), 1u);
    const auto slide = props.Drags().front();
    prop.spin = {0, 0, -2};
    EXPECT_TRUE(props.Step(scene, contact, {}, moving, moving).empty());
    ASSERT_EQ(props.Drags().size(), 1u);
    const auto roll = props.Drags().front();
    EXPECT_NE(roll.sustain, 0u);
    EXPECT_EQ(roll.sustain, slide.sustain);
    EXPECT_LT(roll.state.pitch, slide.state.pitch);
    EXPECT_LT(roll.state.gain_db, slide.state.gain_db);
    prop.spin = {};
    EXPECT_TRUE(props.Step(scene, contact, {}, moving, All({0, 0, 0})).empty());
    EXPECT_TRUE(props.Drags().empty());
}

TEST(PropIslandSounds, AHeavierPropHitsHarder) {
    PropIslandSounds props;
    const auto force = [&](std::uint64_t id) {
        const auto sounds = props.Step(
            Yard(), Touch(0, id, true), {}, All({0.0f, -3.0f, 0.0f}), All(glm::vec3(0.0f)));
        return sounds.at(0).state.parameters[static_cast<std::size_t>(SoundParameter::Intensity)];
    };
    EXPECT_GT(force(7), force(9));
    EXPECT_GT(force(9), 0.0f);
}
