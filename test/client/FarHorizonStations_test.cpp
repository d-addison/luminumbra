#include "core/scenarios/FarHorizonStations.h"

#include <array>
#include <exception>
#include <gtest/gtest.h>
#include <initializer_list>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {
using Luminumbra::Client::ScenarioHarness::BuildFarLodHorizonStations;
const std::string kRow =
    R"({"name":"cave-1","kind":"deep-interior","pose":{"x":4,"y":-48,"z":-8,"yaw":-90,"pitch":0}})";
std::string Manifest(const std::string& rows) {
    return R"({"schema":"luminumbra.farlod_stations.v1","world_preset":"cave_dense","seed":424242,"stations":[)" +
           rows + "]}";
}

TEST(FarHorizonStations, KeepsFinalCaptureWindowAndNeverSkipsAPendingPose) {
    using Luminumbra::Client::ScenarioHarness::FarHorizonSweepIndex;
    for (std::size_t count : {5u, 7u, 8u, 9u}) {
        std::vector<bool> written(count, true);
        written.back() = false;
        EXPECT_EQ(FarHorizonSweepIndex(0.8, written), count - 1);
        EXPECT_LT(FarHorizonSweepIndex(0.79, written), count - 1);
        written[2] = false;
        EXPECT_EQ(FarHorizonSweepIndex(0.98, written), 2u);
        EXPECT_EQ(FarHorizonSweepIndex(0.0, written), 0u);
    }
}

TEST(FarHorizonStations, ManifestAppendsAbsolutePosesAfterFixedViews) {
    const auto fixed = BuildFarLodHorizonStations();
    ASSERT_EQ(fixed.size(), 5u);
    std::istringstream stream(Manifest(kRow));
    const auto stations = BuildFarLodHorizonStations(&stream, "cave_dense", 424242);
    ASSERT_EQ(stations.size(), 6u);
    for (std::size_t i = 0; i < fixed.size(); ++i) {
        EXPECT_EQ(stations[i].name, fixed[i].name);
        EXPECT_FALSE(stations[i].position);
    }
    const auto& extra = stations.back();
    EXPECT_EQ(extra.name, "cave-1");
    EXPECT_EQ(extra.kind, "deep-interior");
    ASSERT_TRUE(extra.position);
    EXPECT_EQ(extra.position.value_or(std::array<double, 3>{}),
              (std::array<double, 3>{4, -48, -8}));
    EXPECT_EQ(extra.yaw_degrees, -90);
}

TEST(FarHorizonStations, RejectsInvalidInputsWithoutFallingBackToFixedViews) {
    const auto reject = [](const std::string& text) {
        std::istringstream stream(text);
        EXPECT_THROW(BuildFarLodHorizonStations(&stream, "cave_dense", 424242), std::exception)
            << text;
    };
    reject("");
    reject(Manifest(""));
    reject(Manifest(kRow + "," + kRow));
    reject(Manifest(kRow) + "{}");
    for (const auto& [before, after] : std::initializer_list<std::pair<std::string, std::string>>{
             {"cave-1", "elevated"},
             {"cave-1", "../bad"},
             {"deep-interior", "invented"},
             {"-48", "true"},
             {"-48", "8388607.75"},
             {"deep-interior", "horizon-16km"},
             {"-90", "180"},
             {"-48", R"(2,"y":-48)"},
             {"424242", "17"},
             {"cave_dense", "default"}}) {
        auto text = Manifest(kRow);
        reject(text.replace(text.find(before), before.size(), after));
    }
}
} // namespace
