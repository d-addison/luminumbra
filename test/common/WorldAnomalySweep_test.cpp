#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/logger.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/spdlog.h>

#include "../../tools/StationDiscoveryArguments.h"
#include "../fixtures/TerrainFixtureParams.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/FarLodStore.h"
#include "world/WorldAnomalySweep.h"

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

// These tool functions are linked into this focused target to exercise the same
// placement adapter and argument handling as the executable, without a process.
namespace Luminumbra::WorldAnomalySweepTool {
std::vector<world::SweepProp>
DressingProps(const Systems::SHIELD_WorldSystem& world, double anchor_x, double anchor_z);
int RunCli(int argc, StationDiscoveryCli::ArgumentChar** argv);
} // namespace Luminumbra::WorldAnomalySweepTool

namespace Luminumbra::world {
namespace {
SweepOptions TestOptions() {
    SweepOptions options;
    options.samples_per_class = 1;
    options.candidate_pool_per_class = 8;
    options.extent_m = 64;
    return options;
}
SweepSource Plane() {
    SweepSource source;
    source.height = [](double, double) {
        return 10.0;
    };
    source.coarse_height = [](double, double, int) {
        return 10.0;
    };
    source.density = [](double, double y, double) {
        return y - 10;
    };
    source.water_level = [](double, double) {
        return -100.0;
    };
    source.surface_break_cell_size_m = 128;
    source.surface_break = [](int x, int z) {
        return SweepSurfaceBreak{x == 0 && z == 0, 0, 0, 0, 20};
    };
    return source;
}

SweepSource WithProps(double lift = 0) {
    auto source = Plane();
    const auto anchor = RunSweep(source, TestOptions()).classes[0].samples[0];
    source.props = [anchor, lift](double x, double z) {
        if (x != anchor.x || z != anchor.z) {
            return std::vector<SweepProp>{};
        }
        return std::vector<SweepProp>{{"tree", x + 1.25, 10 + lift, z - 2.75, 0},
                                      {"rock", x + 2, 9.3, z, 0.7},
                                      {"bush", x + 3, 9.76, z, 0.24}};
    };
    return source;
}

std::vector<SweepFinding> CheckFindings(const SweepReport& report, const std::string& check) {
    std::vector<SweepFinding> matches;
    for (const auto& finding : report.findings) {
        if (finding.check_id == check) {
            matches.push_back(finding);
        }
    }
    return matches;
}

std::int64_t Millimetres(double value) {
    return std::llround(value * 1000);
}

TEST(WorldAnomalySweep, CleanSyntheticWorldHasNoFindings) {
    auto source = WithProps();
    // Thick sky-facing roof, air beneath it, and solid ground below the cave.
    source.density = [](double, double y, double) {
        return y <= 0 || (y < 10 && y > 8.5) ? -1.0 : 1.0;
    };
    const auto report = RunSweep(source, TestOptions());
    EXPECT_TRUE(report.findings.empty()) << ToJson(report);
    EXPECT_EQ(report.props_checked, 3U);
}

TEST(WorldAnomalySweep, FloatingPropReportedAtExactCoordinate) {
    const auto clean = RunSweep(WithProps(), TestOptions());
    EXPECT_TRUE(CheckFindings(clean, "prop_floating").empty());
    const auto report = RunSweep(WithProps(2), TestOptions());
    const auto matches = CheckFindings(report, "prop_floating");
    ASSERT_EQ(matches.size(), 1U);
    EXPECT_EQ(report.findings.size(), 1U);
    const auto& anchor = report.classes[0].samples[0];
    EXPECT_EQ(Millimetres(matches[0].x), Millimetres(anchor.x) + 1250);
    EXPECT_EQ(Millimetres(matches[0].z), Millimetres(anchor.z) - 2750);
    EXPECT_EQ(Millimetres(matches[0].y), 12000);
    EXPECT_EQ(Millimetres(matches[0].measured_m), 2000);
    EXPECT_FALSE(matches[0].no_ground_found);
    EXPECT_TRUE(CheckFindings(RunSweep(WithProps(0.49), TestOptions()), "prop_floating").empty());
    EXPECT_TRUE(CheckFindings(RunSweep(WithProps(0.5), TestOptions()), "prop_floating").empty());
    EXPECT_EQ(CheckFindings(RunSweep(WithProps(0.51), TestOptions()), "prop_floating").size(), 1U);
}

TEST(WorldAnomalySweep, BuriedPropReportedAtExactCoordinate) {
    EXPECT_TRUE(CheckFindings(RunSweep(WithProps(), TestOptions()), "prop_buried").empty());
    const auto report = RunSweep(WithProps(-2), TestOptions());
    const auto matches = CheckFindings(report, "prop_buried");
    ASSERT_EQ(matches.size(), 1U);
    EXPECT_EQ(report.findings.size(), 1U);
    const auto& anchor = report.classes[0].samples[0];
    EXPECT_EQ(Millimetres(matches[0].x), Millimetres(anchor.x) + 1250);
    EXPECT_EQ(Millimetres(matches[0].z), Millimetres(anchor.z) - 2750);
    EXPECT_EQ(Millimetres(matches[0].y), 8000);
    EXPECT_EQ(Millimetres(matches[0].measured_m), -2000);
    const auto deeply_buried =
        CheckFindings(RunSweep(WithProps(-12), TestOptions()), "prop_buried");
    ASSERT_EQ(deeply_buried.size(), 1U);
    EXPECT_EQ(Millimetres(deeply_buried[0].measured_m), -12000);
    EXPECT_TRUE(CheckFindings(RunSweep(WithProps(-0.74), TestOptions()), "prop_buried").empty());
    EXPECT_TRUE(CheckFindings(RunSweep(WithProps(-0.75), TestOptions()), "prop_buried").empty());
    EXPECT_EQ(CheckFindings(RunSweep(WithProps(-0.76), TestOptions()), "prop_buried").size(), 1U);
}

TEST(WorldAnomalySweep, NoGroundAndSolidScanStartAreExplicit) {
    auto source = WithProps();
    source.density = [](double, double, double) {
        return 1.0;
    };
    const auto report = RunSweep(source, TestOptions());
    const auto matches = CheckFindings(report, "prop_floating");
    ASSERT_EQ(matches.size(), 3U);
    for (const auto& finding : matches) {
        EXPECT_TRUE(finding.no_ground_found);
        EXPECT_EQ(finding.measured_m, kSweepColumnDepthM);
    }
    source.density = [](double, double, double) {
        return -1.0;
    };
    const auto covered = RunSweep(source, TestOptions());
    EXPECT_TRUE(covered.findings.empty());
    EXPECT_TRUE(std::any_of(covered.skipped_classes.begin(),
                            covered.skipped_classes.end(),
                            [](const SweepSkip& skip) { return skip.class_id == "prop_surface"; }));
}

SweepSource Roof(double thickness, bool covered = false) {
    auto source = Plane();
    source.density = [thickness, covered](double x, double y, double z) {
        if (x != 0 || z != 0) {
            return y - 10;
        }
        return y < 0 || (y < 10 && y > 10 - thickness) || (covered && y >= 12) ? -1.0 : 1.0;
    };
    return source;
}

TEST(WorldAnomalySweep, ThinRoofReportedWithMeasuredThickness) {
    const auto report = RunSweep(Roof(0.5), TestOptions());
    const auto matches = CheckFindings(report, "thin_roof");
    ASSERT_EQ(matches.size(), 1U);
    EXPECT_EQ(matches[0].class_id, "cave_mouth");
    EXPECT_EQ(Millimetres(matches[0].x), 0);
    EXPECT_EQ(Millimetres(matches[0].z), 0);
    EXPECT_EQ(Millimetres(matches[0].y), 10000);
    EXPECT_NEAR(matches[0].measured_m, 0.5, 0.05);
    EXPECT_TRUE(CheckFindings(RunSweep(Roof(1.5), TestOptions()), "thin_roof").empty());
    EXPECT_TRUE(CheckFindings(RunSweep(Roof(0.5, true), TestOptions()), "thin_roof").empty());
    // Refinement must resolve a non-lattice top and thickness as well.
    auto shifted = Roof(0.5);
    shifted.density = [](double x, double y, double z) {
        if (x != 0 || z != 0) {
            return y - 10;
        }
        return y < 0 || (y < 10.13 && y > 9.60) ? -1.0 : 1.0;
    };
    const auto refined = CheckFindings(RunSweep(shifted, TestOptions()), "thin_roof");
    ASSERT_EQ(refined.size(), 1U);
    EXPECT_EQ(Millimetres(refined[0].y), 10130);
    EXPECT_EQ(Millimetres(refined[0].measured_m), 530);
}

TEST(WorldAnomalySweep, LodSeamCrackReportedAtPerturbedVertex) {
    auto source = Plane();
    const auto clean = RunSweep(source, TestOptions());
    EXPECT_TRUE(CheckFindings(clean, "lod_seam_gap").empty());
    const auto camera = clean.classes[4].samples[0];
    const double seam_x = std::floor((camera.x + 768) / 8) * 8;
    const double seam_z = std::floor(camera.z / 8) * 8 + 4;
    // Perturb exactly one coarse endpoint. Its adjacent odd fine vertex sees
    // half the endpoint displacement through coarse edge interpolation.
    source.coarse_height = [seam_x, seam_z](double x, double z, int spacing) {
        return spacing == 8 && x == seam_x && z == seam_z - 4 ? 12.0 : 10.0;
    };
    const auto report = RunSweep(source, TestOptions());
    const auto matches = CheckFindings(report, "lod_seam_gap");
    ASSERT_EQ(matches.size(), 1U) << ToJson(report);
    EXPECT_EQ(matches[0].detail, "F1/F2@768m");
    EXPECT_EQ(Millimetres(matches[0].x), Millimetres(seam_x));
    EXPECT_EQ(Millimetres(matches[0].z), Millimetres(seam_z));
    EXPECT_EQ(Millimetres(matches[0].measured_m), 1000);
    EXPECT_EQ(matches[0].fine_height_m, 10);
    EXPECT_EQ(matches[0].coarse_height_m, 11);
}

TEST(WorldAnomalySweep, FullResolutionHandoverAndAllTierBoundariesAreChecked) {
    auto source = Plane();
    source.coarse_height = [](double, double, int spacing) {
        return spacing == 4 ? 12.0 : 10.0;
    };
    const auto report = RunSweep(source, TestOptions());
    const auto matches = CheckFindings(report, "lod_seam_gap");
    EXPECT_EQ(matches.size(), 5U);
    EXPECT_TRUE(std::any_of(matches.begin(), matches.end(), [](const SweepFinding& finding) {
        return finding.detail == "full_resolution/F1@768m";
    }));
    // Make every adjacent spacing pair disagree, including V4/V5.
    source.coarse_height = [](double, double, int spacing) {
        return static_cast<double>(spacing);
    };
    const auto tiers = CheckFindings(RunSweep(source, TestOptions()), "lod_seam_gap");
    EXPECT_EQ(tiers.size(), 8U);
    EXPECT_TRUE(std::any_of(tiers.begin(), tiers.end(), [](const SweepFinding& finding) {
        return finding.detail == "V4/V5:height_proxy";
    }));
}

TEST(WorldAnomalySweep, SeededSelectionAndUnavailableClasses) {
    const auto source = Plane();
    const auto options = TestOptions();
    const auto first = RunSweep(source, options);
    EXPECT_EQ(ToJson(first), ToJson(RunSweep(source, options)));
    auto changed = options;
    ++changed.seed;
    const auto second = RunSweep(source, changed);
    EXPECT_NE(first.classes[0].samples[0].x, second.classes[0].samples[0].x);
    EXPECT_NE(ToJson(first), ToJson(second));
    for (const auto& result : first.classes) {
        EXPECT_LE(result.selected, options.samples_per_class);
        EXPECT_EQ(result.selected, result.samples.size());
    }
    EXPECT_EQ(first.classes[0].examined, options.candidate_pool_per_class);
    EXPECT_EQ(first.classes[2].selected, 0U);
    EXPECT_FALSE(first.classes[2].skipped_reason.empty());
    EXPECT_EQ(first.classes[3].selected, 0U);
    EXPECT_FALSE(first.classes[3].skipped_reason.empty());
    auto disabled = source;
    disabled.surface_break_cell_size_m = 0;
    EXPECT_FALSE(RunSweep(disabled, options).classes[1].skipped_reason.empty());
}

TEST(WorldAnomalySweep, ShorelineAndBiomeBisectionSelectActualBorders) {
    auto source = Plane();
    auto options = TestOptions();
    options.samples_per_class = 2;
    options.candidate_pool_per_class = 64;
    source.water_level = [](double x, double) {
        return 10 + x;
    };
    source.biomes_enabled = true;
    source.biome_id = [](double, double z) -> std::uint8_t {
        return z < 0 ? 1 : 2;
    };
    const auto report = RunSweep(source, options);
    ASSERT_EQ(report.classes[2].selected, 2U);
    ASSERT_EQ(report.classes[3].selected, 2U);
    for (const auto& sample : report.classes[2].samples) {
        EXPECT_NEAR(sample.x, 0, 0.001);
    }
    for (const auto& sample : report.classes[3].samples) {
        EXPECT_NEAR(sample.z, 0, 0.001);
    }
    source.biome_id = [](double, double z) -> std::uint8_t {
        if (z < -8) {
            return 1;
        }
        return z > 8 ? 2 : 255;
    };
    const auto unclassified = RunSweep(source, options);
    EXPECT_EQ(unclassified.classes[3].selected, 0U);
    EXPECT_FALSE(unclassified.classes[3].skipped_reason.empty());
}

TEST(WorldAnomalySweep, SlopeRankingAndCaveRankingUseStableTies) {
    auto source = Plane();
    auto options = TestOptions();
    options.samples_per_class = 4;
    source.height = [](double x, double) {
        return x * x;
    };
    source.surface_break_cell_size_m = 32;
    source.surface_break = [](int x, int z) {
        return SweepSurfaceBreak{true, x * 32.0, z * 32.0, 1, 2};
    };
    const auto report = RunSweep(source, options);
    const auto& slopes = report.classes[0].samples;
    ASSERT_EQ(slopes.size(), 4U);
    for (std::size_t i = 1; i < slopes.size(); ++i) {
        EXPECT_GE(std::abs(slopes[i - 1].x), std::abs(slopes[i].x));
    }
    const auto& caves = report.classes[1].samples;
    ASSERT_EQ(caves.size(), 4U);
    EXPECT_EQ(caves[0].x, -64);
    EXPECT_EQ(caves[0].z, -64);
    EXPECT_EQ(caves[1].x, -32);
    EXPECT_EQ(caves[1].z, -64);
}

TEST(WorldAnomalySweep, JsonIsCanonicalPortableAndIntegerValued) {
    const auto report = RunSweep(WithProps(2), TestOptions());
    const auto document = ToJson(report);
    EXPECT_EQ(document, ToJson(RunSweep(WithProps(2), TestOptions())));
    // Construct forbidden host prefixes without embedding local provenance.
    for (const auto* prefix : {"home", "lum", "tmp"}) {
        EXPECT_EQ(document.find(std::string("/") + prefix), std::string::npos);
    }
    EXPECT_FALSE(std::regex_search(document, std::regex("[0-9]{2}:[0-9]{2}")));
    const auto json = nlohmann::json::parse(document);
    EXPECT_EQ(json.at("schema"), "luminumbra.world_anomaly_sweep.v1");
    EXPECT_TRUE(json.at("findings")[0].at("x_mm").is_number_integer());
    EXPECT_EQ(json.at("findings")[0].at("measured_mm"), 2000);
    EXPECT_EQ(json.at("options").at("extent_mm"), 64000);
    EXPECT_FALSE(ToSummary(report).empty());
}

TEST(WorldAnomalySweep, RefusesInvalidOptionsAndProviders) {
    const auto source = Plane();
    auto options = TestOptions();
    for (const double extent : {0.0,
                                -1.0,
                                1e38,
                                std::numeric_limits<double>::infinity(),
                                std::numeric_limits<double>::quiet_NaN()}) {
        options.extent_m = extent;
        EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    }
    options = TestOptions();
    options.samples_per_class = kSweepMaxSamplesPerClass + 1;
    EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    options.samples_per_class = 0;
    EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    options = TestOptions();
    options.candidate_pool_per_class = kSweepMaxCandidatesPerClass + 1;
    EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    options.candidate_pool_per_class = 0;
    EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    options = TestOptions();
    options.seed = -1;
    EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    options.seed = std::numeric_limits<int>::max();
    EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    options = TestOptions();
    options.floating_tolerance_m = -1;
    EXPECT_THROW(RunSweep(source, options), std::invalid_argument);
    auto missing = source;
    missing.density = {};
    EXPECT_THROW(RunSweep(missing, TestOptions()), std::invalid_argument);
    missing = source;
    missing.height = [](double, double) {
        return std::numeric_limits<double>::quiet_NaN();
    };
    EXPECT_THROW(RunSweep(missing, TestOptions()), std::runtime_error);
}

TEST(WorldAnomalySweep, CatalogueAndDensityBudgetsCapActualWork) {
    auto source = Plane();
    source.surface_break_cell_size_m = 1;
    std::size_t cell_calls = 0;
    source.surface_break = [&cell_calls](int, int) {
        ++cell_calls;
        return SweepSurfaceBreak{};
    };
    auto options = TestOptions();
    options.extent_m = 65536;
    const auto catalogue = RunSweep(source, options);
    EXPECT_EQ(cell_calls, kSweepMaxCatalogueCells);
    EXPECT_EQ(catalogue.classes[1].examined, kSweepMaxCatalogueCells);
    EXPECT_FALSE(catalogue.classes[1].skipped_reason.empty());
    source = Plane();
    source.props = [](double x, double z) {
        return std::vector<SweepProp>(1024, SweepProp{"tree", x, 10, z, 0});
    };
    source.density = [](double, double, double) {
        return 1.0;
    };
    const auto exhausted = RunSweep(source, TestOptions());
    EXPECT_EQ(exhausted.density_samples, kSweepMaxDensitySamples);
    EXPECT_TRUE(
        std::any_of(exhausted.skipped_classes.begin(),
                    exhausted.skipped_classes.end(),
                    [](const SweepSkip& skip) { return skip.class_id == "density_checks"; }));
    source.props = [](double, double) {
        return std::vector<SweepProp>(kSweepMaxPropsPerAnchor + 1);
    };
    EXPECT_THROW(RunSweep(source, TestOptions()), std::runtime_error);
}

TEST(WorldAnomalySweep, InvalidQueryResultsAndOptionalProviders) {
    auto source = Plane();
    source.coarse_height = [](double, double, int) {
        return std::numeric_limits<double>::infinity();
    };
    EXPECT_THROW(RunSweep(source, TestOptions()), std::runtime_error);
    source = Plane();
    source.density = [](double, double, double) {
        return std::numeric_limits<double>::quiet_NaN();
    };
    EXPECT_THROW(RunSweep(source, TestOptions()), std::runtime_error);
    source = Plane();
    source.surface_break_cell_size_m = std::numeric_limits<double>::quiet_NaN();
    EXPECT_THROW(RunSweep(source, TestOptions()), std::invalid_argument);
    source.surface_break_cell_size_m = 0.5;
    EXPECT_THROW(RunSweep(source, TestOptions()), std::invalid_argument);
    source = Plane();
    source.surface_break = [](int, int) {
        return SweepSurfaceBreak{true, 0, 0, -1, 0};
    };
    EXPECT_THROW(RunSweep(source, TestOptions()), std::runtime_error);
    source = WithProps();
    source.props = [](double x, double z) {
        return std::vector<SweepProp>{{"rock", x, 10, z, -1}};
    };
    EXPECT_THROW(RunSweep(source, TestOptions()), std::runtime_error);
    source = Plane();
    source.water_level = {};
    source.surface_break = {};
    source.biomes_enabled = true;
    source.biome_id = [](double, double) -> std::uint8_t {
        return 255;
    };
    const auto unavailable = RunSweep(source, TestOptions());
    EXPECT_FALSE(unavailable.classes[1].skipped_reason.empty());
    EXPECT_FALSE(unavailable.classes[2].skipped_reason.empty());
    EXPECT_FALSE(unavailable.classes[3].skipped_reason.empty());
    source = Plane();
    source.props = [](double x, double z) {
        return std::vector<SweepProp>{{"tree", x + kSweepPropRadiusM + 1, 20, z, 0}};
    };
    const auto outside = RunSweep(source, TestOptions());
    EXPECT_EQ(outside.props_checked, 0U);
    EXPECT_TRUE(outside.findings.empty());
}

TEST(WorldAnomalySweep, FindingOrderAndPropCoverageAreExplicit) {
    auto source = Plane();
    source.props = [](double x, double z) {
        return std::vector<SweepProp>{
            {"tree", x + 1, 12, z, 0}, {"rock", x - 1, 8, z, 0}, {"bush", x - 2, 12, z, 0}};
    };
    auto options = TestOptions();
    options.samples_per_class = 4;
    const auto report = RunSweep(source, options);
    EXPECT_EQ(report.prop_anchors, kSweepMaxPropAnchors);
    ASSERT_EQ(report.findings.size(), 6U);
    EXPECT_EQ(report.findings[0].sample_index, 0U);
    EXPECT_EQ(report.findings[0].check_id, "prop_buried");
    EXPECT_EQ(report.findings[1].check_id, "prop_floating");
    EXPECT_LT(report.findings[1].x, report.findings[2].x);
    EXPECT_EQ(report.findings[3].sample_index, 1U);
    EXPECT_TRUE(std::any_of(
        report.skipped_classes.begin(), report.skipped_classes.end(), [](const SweepSkip& skip) {
            return skip.class_id == "props" && !skip.reason.empty();
        }));
}

int Cli(const std::vector<std::string>& words) {
    using Char = StationDiscoveryCli::ArgumentChar;
    std::vector<std::basic_string<Char>> native;
    for (const auto& word : words) {
        native.emplace_back(word.begin(), word.end());
    }
    std::vector<Char*> arguments;
    for (auto& word : native) {
        arguments.push_back(word.data());
    }
    return WorldAnomalySweepTool::RunCli(static_cast<int>(arguments.size()), arguments.data());
}

TEST(WorldAnomalySweep, CliUsageErrorsReturnTwoBeforeOpeningPreset) {
    EXPECT_EQ(Cli({"sweep"}), 2);
    EXPECT_EQ(Cli({"sweep", "--unknown"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "1e38"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--seed", "0"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--samples-per-class", "0"}),
              2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--extent-m", "nan"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--out", ""}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0"}), 1);
}

std::uint64_t ProbeDigest(const Systems::SHIELD_WorldSystem& world) {
    std::uint64_t digest = 14695981039346656037ULL;
    const auto fold = [&digest](std::uint32_t value) {
        digest = (digest ^ value) * 1099511628211ULL;
    };
    for (const auto& position : std::array<std::array<float, 3>, 4>{
             {{0, 10, 0}, {32, 15, -64}, {-80, -20, 96}, {128, 40, 256}}}) {
        fold(std::bit_cast<std::uint32_t>(world.GetTerrainHeightAt(position[0], position[2])));
        fold(std::bit_cast<std::uint32_t>(
            world.get_density_at({position[0], position[1], position[2]})));
        fold(world.BiomeIdAt(position[0], position[2]));
    }
    return digest;
}

TEST(WorldAnomalySweepWorld, SameSeedByteIdenticalAndWorldHashesUnchanged) {
    // Prevent the engine's lazy logger from creating a persistent session log.
    if (!spdlog::get("LUMINUMBRA")) {
        spdlog::register_logger(std::make_shared<spdlog::logger>(
            "LUMINUMBRA", std::make_shared<spdlog::sinks::null_sink_mt>()));
    }
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.surface_breaks_enabled = true;
    params.cliffs_enabled = true;
    params.height_offset = 64;
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    const auto options = TestOptions();
    const Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, options.seed);
    const auto params_hash = World::ComputeTerrainParamsHash(world.get_params(), options.seed);
    const auto water_hash = world.debug_water_state_hash();
    const auto probes = ProbeDigest(world);
    const auto anchor = RunSweep(world, options).classes[0].samples[0];
    const auto placements = WorldAnomalySweepTool::DressingProps(world, anchor.x, anchor.z);
    ASSERT_TRUE(std::any_of(placements.begin(), placements.end(), [](const SweepProp& prop) {
        return prop.kind == "tree";
    }));
    const auto props = [anchor, &placements](double x, double z) {
        return x == anchor.x && z == anchor.z ? placements : std::vector<SweepProp>{};
    };
    const auto first = RunSweep(world, options, props);
    const auto second = RunSweep(world, options, props);
    EXPECT_EQ(ToJson(first), ToJson(second));
    EXPECT_GT(first.prop_anchors, 0U);
    EXPECT_GT(first.props_checked, 0U);
    EXPECT_EQ(World::ComputeTerrainParamsHash(world.get_params(), options.seed), params_hash);
    EXPECT_EQ(world.debug_water_state_hash().hash, water_hash.hash);
    EXPECT_EQ(world.debug_water_state_hash().water_chunks, water_hash.water_chunks);
    EXPECT_EQ(ProbeDigest(world), probes);
}
} // namespace
} // namespace Luminumbra::world
