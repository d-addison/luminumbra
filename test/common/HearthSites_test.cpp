#include "world/HearthSites.h"
#include "world/Hearths.h"

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {
using Luminumbra::world::FindHearthSites;
using Luminumbra::world::HearthSiteRules;
using Luminumbra::world::HearthSkyOpenMilli;
using Luminumbra::world::HearthTerrain;
using Luminumbra::world::kWoodpileLogs;

// A valley that runs along x = 0: a river bed 2 m under the water in the middle, banks that
// rise to a flat plain, and (optionally) a cliff wall that is too steep to camp on.
class Valley final : public HearthTerrain {
public:
    float HeightAt(float x, float z) const override {
        (void)z;
        const float across = std::fabs(x);
        if (across < 6.0f)
            return -2.0f + across * 0.5f; // bed rising to the bank edge, water ends at 4 m
        const float bank = -2.0f + 6.0f * 0.5f;
        if (steep && across >= 6.0f && across < 12.0f)
            return bank + (across - 6.0f) * 2.0f;
        return bank + std::min(across - 6.0f, 3.0f) * 0.1f;
    }
    float WaterLevelAt(float x, float z) const override {
        (void)x;
        (void)z;
        return water ? 0.0f : -1000.0f;
    }
    bool water = true;
    bool steep = false;
};

HearthSiteRules Rules() {
    HearthSiteRules rules;
    std::string error;
    EXPECT_TRUE(HearthSiteRules::Load(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT), rules, error))
        << error;
    return rules;
}

TEST(HearthSitesTest, TheShippedRulesParse) {
    const auto rules = Rules();
    EXPECT_GT(rules.logs, 0u);
    EXPECT_LT(rules.bankMinHeightCm, rules.bankMaxHeightCm);
    EXPECT_GT(rules.maxSites, 0u);
}

TEST(HearthSitesTest, SitesStandOnDryBankWithinReachOfWater) {
    const Valley valley;
    const auto rules = Rules();
    const auto sites = FindHearthSites(rules, valley, 60.0f, 0.0f);
    ASSERT_FALSE(sites.empty());
    for (const auto& site : sites) {
        EXPECT_LE(valley.WaterLevelAt(site.x, site.z), valley.HeightAt(site.x, site.z))
            << "a hearth stands in the water";
        const float over = valley.HeightAt(site.x, site.z) - valley.WaterLevelAt(site.x, site.z);
        EXPECT_GE(over * 100.0f, static_cast<float>(rules.bankMinHeightCm));
        EXPECT_LE(over * 100.0f, static_cast<float>(rules.bankMaxHeightCm));
        EXPECT_LE(std::fabs(site.x), 4.0f + static_cast<float>(rules.waterReachM));
        EXPECT_FLOAT_EQ(site.y, valley.HeightAt(site.x, site.z));
        EXPECT_GE(std::hypot(site.x - 60.0f, site.z),
                  static_cast<float>(rules.minDistanceFromStartM) - 0.01f);
    }
}

TEST(HearthSitesTest, SitesKeepApartAndTheSameGroundGivesTheSameSites) {
    const Valley valley;
    auto rules = Rules();
    rules.maxSites = 4;
    const auto first = FindHearthSites(rules, valley, 30.0f, 10.0f);
    const auto second = FindHearthSites(rules, valley, 30.0f, 10.0f);
    ASSERT_EQ(first.size(), 4u);
    ASSERT_EQ(first.size(), second.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        EXPECT_EQ(first[i], second[i]);
        for (std::size_t j = i + 1; j < first.size(); ++j)
            EXPECT_GE(std::hypot(first[i].x - first[j].x, first[i].z - first[j].z),
                      static_cast<float>(rules.minSpacingM));
    }
}

TEST(HearthSitesTest, WithoutWaterThereIsNoSite) {
    Valley dry;
    dry.water = false;
    EXPECT_TRUE(FindHearthSites(Rules(), dry, 0.0f, 0.0f).empty());
}

TEST(HearthSitesTest, ABankTooSteepToCampOnIsPassedOver) {
    Valley valley;
    valley.steep = true;
    auto rules = Rules();
    rules.bankMaxHeightCm = 5000;    // only the slope may turn the wall away
    rules.minDistanceFromStartM = 2; // the wall is the nearest ground to the start
    const auto sites = FindHearthSites(rules, valley, 0.0f, 0.0f);
    ASSERT_FALSE(sites.empty()) << "the plain behind the wall is still good";
    for (const auto& site : sites) {
        const float across = std::fabs(site.x);
        EXPECT_FALSE(across >= 4.5f && across < 13.5f) << "a hearth stands on the cliff " << across;
    }
}

TEST(HearthSitesTest, ABankAboveTheAllowedHeightIsNotUsed) {
    const Valley valley;
    auto rules = Rules();
    ASSERT_FALSE(FindHearthSites(rules, valley, 60.0f, 0.0f).empty());
    rules.bankMaxHeightCm = rules.bankMinHeightCm + 1; // the plain stands higher than this
    EXPECT_TRUE(FindHearthSites(rules, valley, 60.0f, 0.0f).empty());
}

TEST(HearthSitesTest, EachFaultOfTheRulesIsRefusedAndLeavesTheOutputAlone) {
    std::string good;
    {
        const auto path =
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / HearthSiteRules::kRelativePath;
        std::ifstream file(path, std::ios::binary);
        good.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    ASSERT_FALSE(good.empty());
    HearthSiteRules marker;
    marker.logs = 777;
    std::string error;
    auto refused = [&](const std::string& text) {
        HearthSiteRules out = marker;
        const bool ok = HearthSiteRules::Parse(text, out, error);
        EXPECT_FALSE(ok) << text;
        EXPECT_FALSE(error.empty()) << text;
        EXPECT_EQ(out.logs, 777u) << text;
    };
    auto replaced = [&](const std::string& from, const std::string& to) {
        auto text = good;
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        text.replace(at, from.size(), to);
        return text;
    };
    refused("");
    refused("[]");
    refused("{");
    refused(replaced("luminumbra.game.hearth_sites.v1", "luminumbra.game.hearth_sites.v2"));
    refused(replaced("\"logs\": 6", "\"logs\": 0"));
    refused(replaced("\"logs\": 6", "\"logs\": " + std::to_string(kWoodpileLogs + 1)));
    refused(replaced("\"logs\": 6", "\"logs\": 24"));
    refused(replaced("\"logs\": 6", "\"logs\": -1"));
    refused(replaced("\"logs\": 6", "\"logs\": 6.5"));
    refused(replaced("\"logs\": 6", "\"logs\": \"6\""));
    refused(replaced("\"logs\": 6", "\"logs\": 6, \"logs\": 6"));
    refused(replaced("\"logs\": 6", "\"logs\": 6, \"extra\": 1"));
    refused(replaced("\"grid_step_m\": 4,", ""));
    refused(replaced("\"grid_step_m\": 4", "\"grid_step_m\": 0"));
    refused(replaced("\"water_reach_m\": 14", "\"water_reach_m\": 0"));
    refused(replaced("\"bank_max_height_cm\": 300", "\"bank_max_height_cm\": 40"));
    refused(replaced("\"min_distance_from_start_m\": 12", "\"min_distance_from_start_m\": 160"));
    refused(std::string(10000, ' ') + good);
    HearthSiteRules out = marker;
    EXPECT_TRUE(HearthSiteRules::Parse(good, out, error)) << error;
    EXPECT_NE(out.logs, 777u);
}
TEST(HearthSitesTest, LogsUpToTheWoodpileAreTakenAndMoreRefusedWithTheLimitNamed) {
    std::string good;
    {
        const auto path =
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / HearthSiteRules::kRelativePath;
        std::ifstream file(path, std::ios::binary);
        good.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    auto with = [&](std::size_t logs) {
        auto text = good;
        const std::string from = "\"logs\": 6";
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos);
        text.replace(at, from.size(), "\"logs\": " + std::to_string(logs));
        return text;
    };
    HearthSiteRules rules;
    std::string error;
    ASSERT_TRUE(HearthSiteRules::Parse(with(kWoodpileLogs), rules, error)) << error;
    EXPECT_EQ(rules.logs, kWoodpileLogs);
    ASSERT_FALSE(HearthSiteRules::Parse(with(kWoodpileLogs + 1), rules, error));
    EXPECT_NE(error.find("logs"), std::string::npos) << error;
    EXPECT_NE(error.find(std::to_string(kWoodpileLogs)), std::string::npos)
        << "the refusal does not name the limit: " << error;
}

// Flat ground with a wall of some height from x = wallFrom on.
class Plain final : public HearthTerrain {
public:
    float HeightAt(float x, float z) const override {
        (void)z;
        return x >= wallFrom ? wallHeight : 0.0f;
    }
    float WaterLevelAt(float, float) const override {
        return -1000.0f;
    }
    float wallFrom = 1.0e9f;
    float wallHeight = 0.0f;
};

TEST(HearthSitesTest, SkyOpennessIsWorkedOutFromTheGroundAlone) {
    Plain open;
    EXPECT_EQ(HearthSkyOpenMilli(open, 5.0f, 5.0f), 1000u);
    // A wall 3 m high from 2 m to the east, the eye 1 m over the bed: the horizon rises with
    // tan 1 straight east and tan 0.5 on the two east diagonals (their first sample over the
    // wall is 4 m out), so the sky hidden is (sin 45 deg + 2 sin(atan 0.5)) / 8 = 0.2002.
    Plain walled;
    walled.wallFrom = 2.0f;
    walled.wallHeight = 3.0f;
    EXPECT_EQ(HearthSkyOpenMilli(walled, 0.0f, 0.0f), 800u);
    EXPECT_EQ(HearthSkyOpenMilli(walled, 0.0f, 0.0f), 800u) << "the same ground, another number";
    walled.wallHeight = 12.0f;
    EXPECT_LT(HearthSkyOpenMilli(walled, 0.0f, 0.0f), 700u);
}

TEST(HearthSitesTest, TheValleyBankIsMoreOpenThanTheBed) {
    const Valley valley;
    EXPECT_GT(HearthSkyOpenMilli(valley, 20.0f, 0.0f), HearthSkyOpenMilli(valley, 0.0f, 0.0f));
}
} // namespace
