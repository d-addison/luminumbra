#include "luminumbra_client/audio/Soundscape.h"
#include "luminumbra_common/world/Ecotope.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Luminumbra::Client::AudioModel::AmbientShot;
using Luminumbra::Client::AudioModel::Soundscape;
using Luminumbra::Client::AudioModel::SoundscapeState;
using Luminumbra::World::BiomeDefinition;
using Luminumbra::World::EcotopeSample;
using Json = nlohmann::json;

Json Fixture() {
    return Json::parse(R"({
        "variations": {
            "schema": "luminumbra.variation_set.v1", "kit_id": "grove",
            "sets": [{
                "id": "calls",
                "pool": [
                    {"part": "owl", "weight": 1e30},
                    {"part": "owl_alias", "weight": 1},
                    {"part": "cricket", "weight": 2},
                    {"part": "fox", "weight": 1},
                    {"part": "frog", "weight": 1},
                    {"part": "disabled", "weight": 0}
                ],
                "tint_ramp": [[1,1,1],[1,1,1]], "wear_range": [0,0],
                "scale_range": [1,1], "season_ramp": [1,1,1,1]
            }],
            "bindings": {"soundscape": {"forest": "calls"}}
        },
        "no_repeat": {"forest": 2},
        "biomes": {
            "woodland": {"pool": "forest", "channel": 3, "day": 1, "night": 0},
            "meadow": {"pool": "forest", "channel": 1, "day": 0.5, "night": 1}
        }
    })");
}

Soundscape Compile(const Json& document) {
    return Soundscape::Load(document.dump(), "grove", [](const std::string& part) {
        return part == "owl_alias" ? "owl" : part;
    });
}

class SoundscapeTest : public ::testing::Test {
protected:
    std::vector<BiomeDefinition> biomes = std::vector<BiomeDefinition>(2);
    Soundscape model = Compile(Fixture());

    void SetUp() override {
        biomes.front().id = 7;
        biomes.front().name = "woodland";
        biomes.back().id = 16;
        biomes.back().name = "meadow";
    }

    static EcotopeSample Forest(int, int) {
        EcotopeSample site;
        site.biome = 7;
        site.weights[3] = 255;
        return site;
    }
};

TEST_F(SoundscapeTest, RecordedForestAvoidsRecentCallsAndRegularIntervals) {
    SoundscapeState state;
    std::vector<std::string> calls;
    std::set<int> intervals;
    int last = 0;
    for (int tick = 1; tick <= 3200; ++tick) {
        for (const auto& shot : model.Advance(state, 87, 0.125, {0, 0, 0}, biomes, Forest)) {
            if (last)
                intervals.insert(tick - last);
            last = tick;
            for (std::size_t i = 1; i <= 2 && i <= calls.size(); ++i)
                EXPECT_NE(shot.event, calls[calls.size() - i]);
            calls.push_back(shot.event);
        }
    }
    EXPECT_EQ(calls.size(), 100u);
    EXPECT_GT(intervals.size(), 8u);
    state.activity = 0;
    EXPECT_TRUE(model.Advance(state, 87, 40, {0, 0, 0}, biomes, Forest).empty());
    state.activity = 1;
    EXPECT_EQ(model.Advance(state, 87, 4, {0, 0, 0}, biomes, Forest).size(), 1u);
}

TEST_F(SoundscapeTest, ExcludesLastTwoEmittedEventsEvenAcrossSilentIntervalsAndAliases) {
    SoundscapeState state;
    std::vector<AmbientShot> calls;
    for (int step = 0; step < 900; ++step) {
        const auto shots =
            model.Advance(state, 87, 4, {0, 0, step % 3 == 0 ? 1.f : 0.f}, biomes, Forest);
        calls.insert(calls.end(), shots.begin(), shots.end());
    }
    ASSERT_EQ(calls.size(), 600u);
    int repeats = 0;
    int owls = 0;
    for (std::size_t i = 0; i < calls.size(); ++i) {
        const auto& event = calls.at(i).event;
        EXPECT_FALSE(event.empty());
        EXPECT_NE(event, "disabled");
        EXPECT_NE(event, "owl_alias");
        if (event == "owl")
            ++owls;
        for (std::size_t back = 1; back <= 2 && back <= i; ++back)
            if (event == calls.at(i - back).event)
                ++repeats;
    }
    EXPECT_EQ(repeats, 0);
    // The overwhelmingly heavy first entry wins whenever it becomes eligible again.
    EXPECT_EQ(owls, 200);
    EXPECT_EQ(state.recent.at("forest").size(), 2u);
}

TEST_F(SoundscapeTest, DensityMultipliesTheSelectedEcotopeChannelAndBiomeCrossfade) {
    const auto count = [&](std::uint8_t weight, float night) {
        SoundscapeState state;
        const auto sample = [weight](int x, int z) {
            auto local = Forest(x, z);
            local.weights.fill(255);
            local.weights[3] = weight;
            return local;
        };
        return model.Advance(state, 42, 16384, {0, 0, night}, biomes, sample).size();
    };
    EXPECT_EQ(count(0, 0), 0u);
    EXPECT_EQ(count(255, 0), 4096u);
    EXPECT_NEAR(static_cast<double>(count(64, 0)), 1028., 110.);
    EXPECT_NEAR(static_cast<double>(count(192, 0)), 3084., 110.);
    EXPECT_NEAR(static_cast<double>(count(128, .5f)), 1028., 110.);
    EXPECT_EQ(count(255, 1), 0u);
}

TEST_F(SoundscapeTest, RiverMovesHabitatWeightFromGroundToWetMargins) {
    const auto ground = Soundscape::Habitat(7, .75f, 0);
    EXPECT_EQ(ground.biome, 7);
    EXPECT_EQ(ground.weights[0], 191);
    EXPECT_EQ(ground.weights[1], 191);
    EXPECT_EQ(ground.weights[2], 64);
    const auto bank = Soundscape::Habitat(7, .75f, .5f);
    EXPECT_EQ(bank.weights[0], 96);
    EXPECT_EQ(bank.weights[2], 32);
    const auto water = Soundscape::Habitat(7, .75f, 1);
    EXPECT_EQ(water.weights[0], 0);
    EXPECT_EQ(water.weights[1], 255);
    EXPECT_EQ(water.weights[2], 0);
}

TEST_F(SoundscapeTest, ChoosesTheBiomeAndChannelAtTheEmitterAcrossABoundary) {
    SoundscapeState state;
    const auto sample = [](int x, int z) {
        auto local = Forest(x, z);
        if (x > 0) {
            local.biome = 16;
            local.weights[1] = z > 0 ? 255 : 0;
        }
        return local;
    };
    const auto shots = model.Advance(state, 15, 4096, {-.5f, -.5f, 1}, biomes, sample);
    ASSERT_GT(shots.size(), 100u);
    for (const auto& shot : shots) {
        EXPECT_GT(shot.x, 0);
        EXPECT_GT(shot.z, 0);
        EXPECT_EQ(shot.x % 2, 1);
        EXPECT_EQ(shot.z % 2, 1);
        EXPECT_LE(shot.x, 25);
        EXPECT_LE(shot.z, 25);
    }
}

TEST_F(SoundscapeTest, FixedSeedReplaysTimingSitesAndEventsAcrossFrameSizes) {
    SoundscapeState state;
    const auto full = model.Advance(state, 100, 600, {-17, 43, .3f}, biomes, Forest);
    ASSERT_GT(full.size(), 60u);
    SoundscapeState replay;
    std::vector<AmbientShot> frames;
    for (int frame = 0; frame < 4800; ++frame) {
        const auto shots = model.Advance(replay, 100, .125, {-17, 43, .3f}, biomes, Forest);
        frames.insert(frames.end(), shots.begin(), shots.end());
    }
    EXPECT_EQ(frames, full);
    SoundscapeState other;
    EXPECT_NE(model.Advance(other, 101, 600, {-17, 43, .3f}, biomes, Forest), full);
}

TEST_F(SoundscapeTest, ASilencedEventIsLeftOutAndTheOthersStay) {
    SoundscapeState state;
    const auto full = model.Advance(state, 100, 600, {-17, 43, .3f}, biomes, Forest);
    SoundscapeState quiet;
    quiet.silenced = {"fox"};
    const auto rest = model.Advance(quiet, 100, 600, {-17, 43, .3f}, biomes, Forest);
    std::vector<AmbientShot> expected;
    std::ranges::copy_if(
        full, std::back_inserter(expected), [](const auto& shot) { return shot.event != "fox"; });
    ASSERT_LT(expected.size(), full.size());
    EXPECT_EQ(rest, expected);
}

TEST_F(SoundscapeTest, ZeroWindowAllowsRepeatedWeightedDraws) {
    auto document = Fixture();
    document.at("no_repeat").at("forest") = 0;
    const auto repeatable = Compile(document);
    SoundscapeState state;
    const auto shots = repeatable.Advance(state, 51, 400, {0, 0, 0}, biomes, Forest);
    ASSERT_EQ(shots.size(), 100u);
    for (const auto& shot : shots)
        EXPECT_EQ(shot.event, "owl");
}

TEST_F(SoundscapeTest, IndependentBindingsRetainTheirWindowsWhenCrossingBiomes) {
    auto document = Fixture();
    auto& variations = document.at("variations");
    variations.at("bindings").at("soundscape")["field"] = "calls";
    document.at("no_repeat")["field"] = 1;
    document.at("biomes").at("meadow").at("pool") = "field";
    const auto paired = Compile(document);
    SoundscapeState state;
    const auto meadow = [](int, int) {
        return Soundscape::Habitat(16, 1, 0);
    };
    for (int i = 0; i < 3; ++i) {
        const auto a = paired.Advance(state, 1, 4, {0, 0, 0}, biomes, Forest);
        const auto b = paired.Advance(state, 1, 4, {0, 0, 1}, biomes, meadow);
        ASSERT_EQ(a.size(), 1u);
        ASSERT_EQ(b.size(), 1u);
        EXPECT_EQ(a.front().event == "owl", i == 0);
        EXPECT_EQ(b.front().event == "owl", i != 1);
    }
}

TEST_F(SoundscapeTest, RejectsUnsatisfiableWindowsBadChannelsAndMissingEvents) {
    auto document = Fixture();
    document.at("no_repeat").at("forest") = 4;
    EXPECT_THROW(Compile(document), std::invalid_argument);
    document = Fixture();
    document.at("biomes").at("woodland").at("channel") = 8;
    EXPECT_THROW(Compile(document), std::invalid_argument);
    EXPECT_THROW(Soundscape::Load(
                     Fixture().dump(), "grove", [](const std::string&) { return std::string{}; }),
                 std::invalid_argument);
}

TEST_F(SoundscapeTest, ShippedPoolsResolveToSpatialOneShotsAndPlayAtDusk) {
    const auto audio = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/audio";
    const auto bank = Json::parse(std::ifstream(audio / "sfx_main.bank.json"));
    const auto document = Json::parse(std::ifstream(audio / "soundscape.json"));
    const auto shipped = Soundscape::Load(document.dump(), "sfx_main", [&](const std::string& key) {
        const auto& event = bank.at("events").at(key);
        EXPECT_TRUE(event.value("is_3d", false));
        EXPECT_FALSE(event.value("is_2d", false));
        EXPECT_FALSE(event.value("looping", false));
        EXPECT_FALSE(event.at("files").empty());
        return key;
    });
    SoundscapeState state;
    const auto shots = shipped.Advance(state, 999, 2400, {0, 0, .5f}, biomes, [](int, int) {
        return Soundscape::Habitat(7, .84f, 0);
    });
    ASSERT_GT(shots.size(), 50u);
    std::set<std::string> heard;
    for (const auto& shot : shots)
        heard.insert(shot.event);
    EXPECT_GE(heard.size(), 3u);
}
} // namespace
