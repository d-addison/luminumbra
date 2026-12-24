#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/logger.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/spdlog.h>

#include "../../tools/HydroDomain.h"
#include "../../tools/StationDiscoveryArguments.h"
#include "../../tools/WorldAnomalyChecks.h"
#include "../fixtures/TerrainFixtureParams.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/Chunk.h"
#include "world/FarLodStore.h"
#include "world/TerrainPresetLoader.h"
#include "world/WorldAnomalySweep.h"

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

// These tool functions are linked into this focused target to exercise the same
// placement adapter and argument handling as the executable, without a process.
namespace Luminumbra::WorldAnomalySweepTool {
std::vector<world::SweepProp>
DressingProps(const Systems::SHIELD_WorldSystem& world, double anchor_x, double anchor_z);
void CheckTerrainQueryParameters(const Systems::TerrainGenParams& params);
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
    source.volume_density = [](double, double y, double, double h, int) {
        return y - h;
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

// True when the text holds two digits, a colon and two digits (a clock time). A plain
// scan: std::regex is not allowed in strict-warning sources (GCC 13 Debug ASan).
bool HasClockTime(const std::string& text) {
    const auto digit = [&](std::size_t index) {
        return text[index] >= '0' && text[index] <= '9';
    };
    for (std::size_t i = 0; i + 5 <= text.size(); ++i) {
        if (digit(i) && digit(i + 1) && text[i + 2] == ':' && digit(i + 3) && digit(i + 4)) {
            return true;
        }
    }
    return false;
}

std::int64_t Millimetres(double value) {
    return std::llround(value * 1000);
}

// Supply independent chunk lattices. A scalar world-space height callback cannot
// express two different answers on opposite sides of the same shared face.
struct ChunkFixture {
    bool split_face = false;
    bool split_sdf = false;
    bool thin_roof = false;
    int roof_height = 10;
    double prop_offset = 0;

    void Generate(Chunk& chunk) const {
        const auto coords = chunk.get_coords();
        constexpr std::size_t width = CHUNK_SIZE_X + 1;
        constexpr std::size_t height = CHUNK_SIZE_Y + 1;
        chunk.heightmap_data.assign(width * (CHUNK_SIZE_Z + 1), 10);
        chunk.sdf_data.resize(chunk.heightmap_data.size() * height);
        for (std::size_t z = 0; z <= CHUNK_SIZE_Z; ++z) {
            for (std::size_t x = 0; x <= CHUNK_SIZE_X; ++x) {
                const bool origin = coords.x == 0 && coords.z == 0;
                const bool damaged = origin && split_face && x == CHUNK_SIZE_X && z == 3;
                const bool opening = origin && x == 4 && z == 6;
                const float surface =
                    opening ? static_cast<float>(roof_height) : (damaged ? 12.0f : 10.0f);
                chunk.heightmap_data[x + width * z] = surface;
                for (std::size_t y = 0; y <= CHUNK_SIZE_Y; ++y) {
                    const int wy = coords.y * CHUNK_SIZE_Y + static_cast<int>(y);
                    const bool cave =
                        opening && wy >= roof_height - 8 && wy <= roof_height - (thin_roof ? 2 : 3);
                    const bool shifted = origin && split_sdf && x == 7 && z == CHUNK_SIZE_Z;
                    chunk.sdf_data[x + width * (y + height * z)] =
                        cave ? 1.0f : static_cast<float>(wy) - (shifted ? 11.0f : surface);
                }
            }
        }
    }

    SweepReport Run() const {
        auto options = TestOptions();
        options.thin_roof_threshold_m = 2;
        auto source = Plane();
        source.props = [this](double x, double z) {
            return std::vector<SweepProp>{{"tree", x, 10 + prop_offset, z, 0}};
        };
        return WorldAnomalySweepTool::RunVoxelSweep(
            source, options, [this](Chunk& chunk) { Generate(chunk); });
    }
};

TEST(WorldAnomalySweep, SharedChunkFaceFindsDisagreementAtOneWorldCoordinate) {
    ChunkFixture fixture;
    EXPECT_TRUE(fixture.Run().findings.empty());
    fixture.split_face = true;
    const auto seams = CheckFindings(fixture.Run(), "chunk_seam_gap");
    ASSERT_EQ(seams.size(), 1U);
    EXPECT_EQ(seams.front().x, CHUNK_SIZE_X);
    EXPECT_EQ(seams.front().z, 3);
    EXPECT_EQ(seams.front().measured_m, 2);
    EXPECT_EQ(seams.front().threshold_m, 0.25);
}

TEST(WorldAnomalySweep, ReviewCamerasFollowOnlyFindingsAndRepeatExactly) {
    using WorldAnomalySweepTool::VoxelSweepJson;
    ChunkFixture fixture;
    const auto clean = VoxelSweepJson(fixture.Run(), "fixture");
    EXPECT_EQ(clean.find("review_camera"), std::string::npos);
    fixture.split_face = true;
    fixture.thin_roof = true;
    fixture.prop_offset = -2;
    const auto first = VoxelSweepJson(fixture.Run(), "fixture");
    EXPECT_EQ(first, VoxelSweepJson(fixture.Run(), "fixture"));
    const auto report = nlohmann::json::parse(first);
    ASSERT_GE(report.at("findings").size(), 3U);
    for (const auto& finding : report.at("findings")) {
        ASSERT_TRUE(finding.contains("review_camera")) << finding;
        const auto& camera = finding.at("review_camera");
        EXPECT_EQ(
            camera.at("target_mm"),
            nlohmann::json::array({finding.at("x_mm"), finding.at("y_mm"), finding.at("z_mm")}));
        const auto& eye = camera.at("position_mm");
        ASSERT_EQ(eye.size(), 3U);
        EXPECT_TRUE(std::ranges::all_of(eye, [](const auto& n) { return n.is_number_integer(); }));
        EXPECT_GT(eye[1], 10000);
        EXPECT_NE(eye[2], finding.at("z_mm"));
    }
}

TEST(WorldAnomalySweep, ZFaceDetectsVoxelDisagreementWithIdenticalHeightmaps) {
    ChunkFixture fixture;
    fixture.split_sdf = true;
    const auto seams = CheckFindings(fixture.Run(), "chunk_seam_gap");
    ASSERT_EQ(seams.size(), 1U);
    EXPECT_EQ(seams.front().x, 7);
    EXPECT_EQ(seams.front().z, CHUNK_SIZE_Z);
    EXPECT_EQ(seams.front().measured_m, 1);
}

TEST(WorldAnomalySweep, RoofInFixtureChunkOutsideCentreColumn) {
    ChunkFixture fixture;
    EXPECT_TRUE(fixture.Run().findings.empty());
    fixture.thin_roof = true;
    const auto roofs = CheckFindings(fixture.Run(), "thin_roof");
    ASSERT_EQ(roofs.size(), 1U);
    EXPECT_EQ(roofs.front().x, 4);
    EXPECT_EQ(roofs.front().z, 6);
    EXPECT_EQ(roofs.front().measured_m, 1);
    EXPECT_EQ(roofs.front().threshold_m, 2);
}

TEST(WorldAnomalySweep, RoofOverAirInTheSlabBelow) {
    ChunkFixture fixture;
    fixture.roof_height = 1;
    EXPECT_TRUE(CheckFindings(fixture.Run(), "thin_roof").empty());
    fixture.thin_roof = true;
    const auto roofs = CheckFindings(fixture.Run(), "thin_roof");
    ASSERT_EQ(roofs.size(), 1U);
    EXPECT_EQ(roofs.front().y, 1);
    EXPECT_EQ(roofs.front().measured_m, 1);
}

TEST(WorldAnomalySweep, VoxelSupportDistinguishesSolidFromMissingGround) {
    const auto run = [](float density, double base = 10) {
        auto source = Plane();
        source.props = [base](double x, double z) {
            return std::vector<SweepProp>{{"tree", x, base, z, 0}};
        };
        return WorldAnomalySweepTool::RunVoxelSweep(source, TestOptions(), [density](Chunk& chunk) {
            ChunkFixture{}.Generate(chunk);
            std::ranges::fill(chunk.sdf_data, density);
        });
    };
    const auto air = run(1);
    ASSERT_GT(air.props_checked, 0U);
    ASSERT_EQ(air.findings.size(), air.props_checked);
    for (const auto& finding : air.findings) {
        EXPECT_EQ(finding.check_id, "prop_floating");
        EXPECT_TRUE(finding.no_ground_found);
    }
    EXPECT_TRUE(run(1, -100).findings.empty());
    const auto solid = run(-1);
    EXPECT_TRUE(solid.findings.empty());
    EXPECT_TRUE(std::ranges::any_of(solid.skipped_classes, [](const SweepSkip& skip) {
        return skip.class_id == "prop_surface";
    }));
}

TEST(WorldAnomalySweep, VoxelSupportCoversEverySelectedAnchorIncludingTheLastClass) {
    ChunkFixture fixture;
    fixture.prop_offset = 0.5;
    const auto clean = fixture.Run();
    EXPECT_TRUE(clean.findings.empty());
    std::size_t selected = 0;
    for (const auto& category : clean.classes) {
        selected += category.selected;
    }
    EXPECT_EQ(clean.prop_anchors, selected);
    fixture.prop_offset = 2;
    const auto report = fixture.Run();
    const auto floating = CheckFindings(report, "prop_floating");
    ASSERT_EQ(floating.size(), selected);
    EXPECT_EQ(floating.back().class_id, "lod_seam");
    EXPECT_EQ(floating.back().measured_m, 2);
    const auto json =
        nlohmann::json::parse(WorldAnomalySweepTool::VoxelSweepJson(report, "fixture"));
    EXPECT_EQ(json.at("options").at("seed"), TestOptions().seed);
    EXPECT_EQ(json.at("options").at("chunk_seam_tolerance_mm"), 250);
    for (const auto& category : json.at("classes")) {
        EXPECT_EQ(category.at("finding_count"), category.at("selected"));
    }
    fixture.prop_offset = -2;
    const auto buried = CheckFindings(fixture.Run(), "prop_buried");
    ASSERT_EQ(buried.size(), selected);
    EXPECT_EQ(buried.back().measured_m, -2);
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
    const auto probes = PlanLegacySeamProbes(camera.x, camera.z);
    const auto edge = std::find_if(probes.begin(), probes.end(), [](const SweepSeamProbe& probe) {
        return probe.detail == "region_x:F1/F2";
    });
    ASSERT_NE(edge, probes.end());
    const double seam_x = edge->x;
    const double seam_z = edge->z;
    // Perturb exactly one coarse endpoint. Its adjacent odd fine vertex sees
    // half the endpoint displacement through coarse edge interpolation.
    source.coarse_height = [seam_x, seam_z](double x, double z, int spacing) {
        return spacing == 8 && x == seam_x && z == seam_z - 4 ? 28.0 : 10.0;
    };
    const auto report = RunSweep(source, TestOptions());
    const auto matches = CheckFindings(report, "lod_seam_gap");
    ASSERT_EQ(matches.size(), 1U) << ToJson(report);
    EXPECT_EQ(matches[0].detail, "region_x:F1/F2");
    EXPECT_EQ(Millimetres(matches[0].x), Millimetres(seam_x));
    EXPECT_EQ(Millimetres(matches[0].z), Millimetres(seam_z));
    EXPECT_EQ(Millimetres(matches[0].measured_m), 1000);
    EXPECT_EQ(matches[0].fine_height_m, 10);
    EXPECT_EQ(matches[0].coarse_height_m, 19);
    const auto document = nlohmann::json::parse(ToJson(report));
    const auto& finding = document.at("findings").at(0);
    ASSERT_TRUE(finding.contains("review_camera"));
    const auto& review = finding.at("review_camera");
    EXPECT_EQ(review.at("position_mm").at(0), Millimetres(camera.x));
    EXPECT_EQ(review.at("position_mm").at(2), Millimetres(camera.z));
    EXPECT_GT(review.at("position_mm").at(1), 10000);
    EXPECT_EQ(review.at("target_mm"),
              nlohmann::json::array({Millimetres(seam_x), 10000, Millimetres(seam_z)}));
}

TEST(WorldAnomalySweep, OnlyTheHigherLegacySkirtCanCoverTheStep) {
    for (double offset : {-8.25, -8.5, 4.25, 4.5}) {
        auto source = Plane();
        source.coarse_height = [offset](double, double, int step) {
            return step == 4 ? 10.0 + offset : 10.0;
        };
        const auto gaps = CheckFindings(RunSweep(source, TestOptions()), "lod_seam_gap");
        const auto regions = std::ranges::count_if(
            gaps, [](const SweepFinding& f) { return f.detail.starts_with("region_"); });
        EXPECT_EQ(regions > 0, offset == -8.5 || offset == 4.5) << offset;
    }
}

TEST(WorldAnomalySweep, VolumeProxyUsesTheTierFieldAtOneColumn) {
    auto source = Plane();
    source.coarse_height = [](double, double z, int) {
        return 10.0 + std::cos(z);
    };
    source.volume_density = [](double, double y, double z, double, int) {
        return y - (10.0 + std::cos(z));
    };
    for (const auto& gap : CheckFindings(RunSweep(source, TestOptions()), "lod_seam_gap"))
        EXPECT_FALSE(gap.detail.starts_with("V")) << gap.detail;

    source.volume_density = [](double, double y, double, double, int step) {
        return y - (step == 8 ? 10.5 : 10.0);
    };
    source.coarse_height = Plane().coarse_height;
    const auto gaps = CheckFindings(RunSweep(source, TestOptions()), "lod_seam_gap");
    ASSERT_EQ(gaps.size(), 2u);
    for (const auto& gap : gaps) {
        EXPECT_EQ(gap.measured_m, 0.5);
        EXPECT_TRUE(gap.detail == "V1/V2:height_proxy" || gap.detail == "V2/V3:height_proxy");
    }
    source.volume_density = [](double, double, double, double, int) {
        return 1.0;
    };
    EXPECT_THROW(RunSweep(source, TestOptions()), std::runtime_error);
}

TEST(WorldAnomalySweep, FullResolutionHandoverAndAllTierBoundariesAreChecked) {
    auto source = Plane();
    source.coarse_height = [](double, double, int spacing) {
        return spacing == 4 ? 16.0 : 10.0;
    };
    source.volume_density = [](double, double y, double, double h, int step) {
        return y - h - (step == 4 ? 2.0 : 0.0);
    };
    const auto report = RunSweep(source, TestOptions());
    const auto camera = report.classes[4].samples[0];
    const auto legacy_probes = PlanLegacySeamProbes(camera.x, camera.z).size();
    const auto matches = CheckFindings(report, "lod_seam_gap");
    // Every ownership-edge and handover probe, plus V1/V2 (the only ladder pair whose
    // fine side is the 4 m spacing); the other ladder pairs agree here.
    EXPECT_EQ(matches.size(), legacy_probes + 1);
    EXPECT_TRUE(std::any_of(matches.begin(), matches.end(), [](const SweepFinding& finding) {
        return finding.detail == "full_resolution/F1@176m";
    }));
    // Make every adjacent spacing pair disagree, including V4/V5.
    source.volume_density = [](double, double y, double, double h, int step) {
        return y - h + step;
    };
    const auto tiers = CheckFindings(RunSweep(source, TestOptions()), "lod_seam_gap");
    EXPECT_EQ(tiers.size(), legacy_probes + 4);
    EXPECT_TRUE(std::any_of(tiers.begin(), tiers.end(), [](const SweepFinding& finding) {
        return finding.detail == "V4/V5:height_proxy";
    }));
}

// Independent ownership oracle for the legacy F1/F2 admission: a region takes F1 when
// its nearest-point distance to the camera is under the F1 range, otherwise F2.
bool RegionOwnedByF1(int rx, int rz, double camera_x, double camera_z) {
    const double size = World::kFarLodRegionSizeMeters;
    const double dx = std::max({rx * size - camera_x, 0.0, camera_x - (rx + 1) * size});
    const double dz = std::max({rz * size - camera_z, 0.0, camera_z - (rz + 1) * size});
    return std::sqrt(dx * dx + dz * dz) < 768.0;
}

SweepOptions SeamOptions(int seed) {
    auto options = TestOptions();
    options.seed = seed;
    options.extent_m = 2000;
    return options;
}

SweepSource FineTierOffsetPlane() {
    auto source = Plane();
    source.coarse_height = [](double, double, int spacing) {
        return spacing == 4 ? 16.0 : 10.0;
    };
    return source;
}

TEST(WorldAnomalySweep, SeamProbesFollowActualTierOwnershipEdges) {
    const auto source = FineTierOffsetPlane();
    for (int seed = 1; seed <= 12; ++seed) {
        const auto report = RunSweep(source, SeamOptions(seed));
        const auto camera = report.classes[4].samples[0];
        const int camera_rx =
            static_cast<int>(std::floor(camera.x / World::kFarLodRegionSizeMeters));
        const int camera_rz =
            static_cast<int>(std::floor(camera.z / World::kFarLodRegionSizeMeters));
        // Every edge where the owner changes between adjacent regions, from the oracle.
        std::set<std::tuple<std::string, std::int64_t, std::int64_t>> expected;
        for (int rz = camera_rz - 5; rz <= camera_rz + 5; ++rz) {
            for (int rx = camera_rx - 5; rx <= camera_rx + 5; ++rx) {
                const bool here = RegionOwnedByF1(rx, rz, camera.x, camera.z);
                if (here != RegionOwnedByF1(rx + 1, rz, camera.x, camera.z)) {
                    expected.insert({"region_x:F1/F2", (rx + 1) * 512LL, rz});
                }
                if (here != RegionOwnedByF1(rx, rz + 1, camera.x, camera.z)) {
                    expected.insert({"region_z:F1/F2", (rz + 1) * 512LL, rx});
                }
            }
        }
        std::set<std::tuple<std::string, std::int64_t, std::int64_t>> probed;
        std::size_t region_findings = 0;
        for (const auto& finding : CheckFindings(report, "lod_seam_gap")) {
            if (finding.detail.rfind("region_", 0) != 0) {
                continue;
            }
            ++region_findings;
            const bool along_x_edge = finding.detail == "region_x:F1/F2";
            const double edge = along_x_edge ? finding.x : finding.z;
            const double along = along_x_edge ? finding.z : finding.x;
            EXPECT_EQ(std::fmod(edge, 512.0), 0.0) << "seed " << seed << " " << finding.detail;
            // The probe is an odd fine vertex on the shared edge, inside one region span.
            EXPECT_EQ(std::fmod(std::fabs(along), 8.0), 4.0) << "seed " << seed;
            probed.insert({finding.detail,
                           static_cast<std::int64_t>(edge),
                           static_cast<std::int64_t>(std::floor(along / 512.0))});
        }
        EXPECT_EQ(region_findings, probed.size()) << "duplicate seam probe, seed " << seed;
        EXPECT_FALSE(expected.empty()) << "seed " << seed;
        EXPECT_EQ(probed, expected) << "seed " << seed << " camera " << camera.x << "," << camera.z;
    }
}

TEST(WorldAnomalySweep, LiveHandoverIsProbedAtTheInnerClipNotTheF1Range) {
    const auto source = FineTierOffsetPlane();
    for (int seed = 1; seed <= 12; ++seed) {
        const auto report = RunSweep(source, SeamOptions(seed));
        const auto camera = report.classes[4].samples[0];
        std::size_t handovers = 0;
        for (const auto& finding : CheckFindings(report, "lod_seam_gap")) {
            EXPECT_EQ(finding.detail.find("768"), std::string::npos) << finding.detail;
            if (finding.detail == "full_resolution/F1@176m") {
                ++handovers;
                EXPECT_LE(finding.x, camera.x + 176) << "seed " << seed;
                EXPECT_GT(finding.x, camera.x + 176 - 4) << "seed " << seed;
            }
        }
        EXPECT_EQ(handovers, 1U) << "seed " << seed;
    }
}

TEST(WorldAnomalySweep, SeamProbePlanForKnownCameraHasExactOwnershipEdges) {
    // Camera (100, 100): region (1, 0) is 412 m away (fine tier) and region (2, 0) is 924 m
    // away (coarse tier), so the owner changes at X = 1024, not at camera X + 768 = 868.
    const auto probes = PlanLegacySeamProbes(100, 100);
    const auto find = [&](const std::string& detail, double x, double z) {
        return std::count_if(probes.begin(), probes.end(), [&](const SweepSeamProbe& probe) {
            return probe.detail == detail && probe.x == x && probe.z == z;
        });
    };
    EXPECT_EQ(find("region_x:F1/F2", 1024, 100), 1);
    EXPECT_EQ(find("region_x:F1/F2", -1024, 100), 1);
    // The next row clamps to its nearest odd fine vertex inside the region.
    EXPECT_EQ(find("region_x:F1/F2", 1024, -4), 1);
    EXPECT_EQ(find("region_z:F1/F2", 100, 1024), 1);
    EXPECT_EQ(find("region_z:F1/F2", 516, 1024), 1);
    for (const auto& probe : probes) {
        if (probe.full_resolution) {
            continue;
        }
        const bool x_edge = probe.detail == "region_x:F1/F2";
        const double edge = x_edge ? probe.x : probe.z;
        const double along = x_edge ? probe.z : probe.x;
        const int lower = static_cast<int>(edge / 512) - 1;
        const int row = static_cast<int>(std::floor(along / 512));
        // Owners on either side of every probed edge differ; same-owner edges are absent.
        const bool near_side =
            x_edge ? RegionOwnedByF1(lower, row, 100, 100) : RegionOwnedByF1(row, lower, 100, 100);
        const bool far_side = x_edge ? RegionOwnedByF1(lower + 1, row, 100, 100)
                                     : RegionOwnedByF1(row, lower + 1, 100, 100);
        EXPECT_NE(near_side, far_side) << probe.detail << " " << probe.x << "," << probe.z;
    }
    // The old camera-relative 768 m probe is gone; only ownership edges and the handover remain.
    for (const auto& probe : probes) {
        EXPECT_EQ(probe.detail.find("768"), std::string::npos) << probe.detail;
        EXPECT_NE(probe.x, 868);
    }
    // The live handover sits at the 176 m inner clip, where the owner is F1.
    ASSERT_EQ(find("full_resolution/F1@176m", 276, 100), 1);
    const auto handover = std::find_if(
        probes.begin(), probes.end(), [](const SweepSeamProbe& p) { return p.full_resolution; });
    EXPECT_EQ(handover->fine_step, 4);
    EXPECT_EQ(std::count_if(probes.begin(),
                            probes.end(),
                            [](const SweepSeamProbe& p) { return p.full_resolution; }),
              1);
}

TEST(WorldAnomalySweep, SeamProbesShareTheRenderersAdmissionRule) {
    EXPECT_EQ(World::kFarLodF1OuterRangeMeters, 768.0f);
    EXPECT_EQ(World::kFarLodLiveInnerClipMeters, 176.0f);
    EXPECT_EQ(World::FarLodTierForNearestDistance(767.99f), World::FarLodTier::F1);
    EXPECT_EQ(World::FarLodTierForNearestDistance(768.0f), World::FarLodTier::F2);
    EXPECT_EQ(World::FarLodRegionNearestDistance(1, 0, 100, 100), 412.0f);
    EXPECT_EQ(World::FarLodRegionNearestDistance(0, 0, 100, 100), 0.0f);
    // The renderer must call the shared predicate, not a private copy that could drift.
    const auto read = [](const char* relative) {
        std::ifstream stream(std::string(LUMINUMBRA_SOURCE_ROOT) + "/" + relative);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    };
    const auto renderer = read("src/luminumbra_client/rendering/FarLodSystem.cpp");
    const auto header = read("src/luminumbra_client/rendering/FarLodSystem.h");
    ASSERT_FALSE(renderer.empty());
    ASSERT_FALSE(header.empty());
    EXPECT_NE(renderer.find("World::FarLodTierForNearestDistance(nearest)"), std::string::npos);
    EXPECT_NE(renderer.find("World::FarLodRegionNearestDistance(rx, rz, position.x, position.z)"),
              std::string::npos);
    EXPECT_EQ(renderer.find("nearest < kF1OuterRangeMeters"), std::string::npos);
    EXPECT_NE(header.find("kFarClipInnerRadiusMeters = World::kFarLodLiveInnerClipMeters"),
              std::string::npos);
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
    changed.sampling_seed = options.seed;
    const auto fixed = nlohmann::json::parse(ToJson(RunSweep(source, changed)));
    EXPECT_EQ(fixed.at("options").at("seed"), changed.seed);
    EXPECT_EQ(fixed.at("options").at("sampling_seed"), options.seed);
    EXPECT_EQ(fixed.at("classes"), nlohmann::json::parse(ToJson(first)).at("classes"));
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
        // Keep the parabola across the entire slope pool and its gradients.
        // Distant volume columns also query this height, up to 8 km away.
        return std::min(x * x, 10000.0);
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
    EXPECT_FALSE(HasClockTime(document));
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

int Cli(const std::vector<std::string>& words,
        const std::filesystem::path& preset = {},
        const std::filesystem::path& output = {}) {
    using Char = StationDiscoveryCli::ArgumentChar;
    std::vector<std::basic_string<Char>> native;
    for (const auto& word : words) {
        native.emplace_back(word.begin(), word.end());
    }
    if (!preset.empty()) {
        native.push_back(std::filesystem::path("--preset").native());
        native.push_back(preset.native());
    }
    if (!output.empty()) {
        native.push_back(std::filesystem::path("--out").native());
        native.push_back(output.native());
    }
    std::vector<Char*> arguments;
    for (auto& word : native) {
        arguments.push_back(word.data());
    }
    return WorldAnomalySweepTool::RunCli(static_cast<int>(arguments.size()), arguments.data());
}

TEST(WorldAnomalySweep, HydroValidationPrecedesWorldConstruction) {
    std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                        "tools/world_anomaly_sweep.cpp");
    ASSERT_TRUE(input.good());
    const std::string source{std::istreambuf_iterator<char>(input), {}};
    const auto load = source.find("const auto loaded = LoadTerrainPreset(");
    ASSERT_NE(load, std::string::npos);
    const auto validation = source.find("Tools::CheckHydroDomain(", load);
    ASSERT_NE(validation, std::string::npos);
    EXPECT_LT(validation, source.find("const Systems::SHIELD_WorldSystem world(", load));
}

TEST(WorldAnomalySweep, SharedHydroParameterBounds) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.hydro_enabled = true;
    for (const int iterations : {0, 512}) {
        params.hydro_iterations = iterations;
        EXPECT_NO_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64));
    }
    for (const int iterations : {-1, 513, 10000, std::numeric_limits<int>::max()}) {
        params.hydro_iterations = iterations;
        EXPECT_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64), std::runtime_error);
    }
    params.hydro_iterations = 0;
    for (const float cell_size : {0x1p-39f, 8.0f}) {
        params.hydro_cell_size_m = cell_size;
        EXPECT_NO_THROW(Tools::CheckHydroDomain(params, {0, 0}, 65536));
    }
    for (const float cell_size : {-1.0f,
                                  0.0f,
                                  0x1p-40f,
                                  std::numeric_limits<float>::infinity(),
                                  std::numeric_limits<float>::quiet_NaN()}) {
        params.hydro_cell_size_m = cell_size;
        EXPECT_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64), std::runtime_error);
    }
    params.hydro_cell_size_m = 8;
    for (auto member : {&Systems::TerrainGenParams::hydro_talus_height,
                        &Systems::TerrainGenParams::hydro_rain_per_sweep,
                        &Systems::TerrainGenParams::hydro_solubility,
                        &Systems::TerrainGenParams::hydro_sediment_capacity,
                        &Systems::TerrainGenParams::hydro_max_offset,
                        &Systems::TerrainGenParams::hydro_thermal_rate,
                        &Systems::TerrainGenParams::hydro_deposition,
                        &Systems::TerrainGenParams::hydro_evaporation}) {
        const float saved = params.*member;
        for (const float value : {-1.0f,
                                  std::numeric_limits<float>::infinity(),
                                  std::numeric_limits<float>::quiet_NaN()}) {
            params.*member = value;
            EXPECT_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64), std::runtime_error);
        }
        params.*member = 0;
        EXPECT_NO_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64));
        params.*member = saved;
    }
    for (auto member : {&Systems::TerrainGenParams::hydro_thermal_rate,
                        &Systems::TerrainGenParams::hydro_deposition,
                        &Systems::TerrainGenParams::hydro_evaporation}) {
        const float saved = params.*member;
        params.*member = 1;
        EXPECT_NO_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64));
        params.*member = 1.01f;
        EXPECT_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64), std::runtime_error);
        params.*member = saved;
    }
    params.hydro_enabled = false;
    params.hydro_iterations = 10000;
    params.hydro_cell_size_m = std::numeric_limits<float>::quiet_NaN();
    EXPECT_NO_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64));
}

TEST(WorldAnomalySweep, SharedHydroQueryAndHaloBounds) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.hydro_enabled = true;
    params.hydro_iterations = 0;
    params.hydro_cell_size_m = 8;
    EXPECT_NO_THROW(Tools::CheckHydroDomain(params, {1, -1}, 1.5));
    for (const double edge : {-8388607.0, 8388607.0}) {
        EXPECT_THROW(Tools::CheckHydroDomain(params, {edge, 0}, 0.5), std::runtime_error);
        EXPECT_THROW(Tools::CheckHydroDomain(params, {0, edge}, 0.5), std::runtime_error);
    }
    params.hydro_cell_size_m = 1e38f;
    EXPECT_THROW(Tools::CheckHydroDomain(params, {0, 0}, 64), std::runtime_error);
    params.hydro_cell_size_m = 0x1p-39f;
    for (const double edge : {-16777216.0, 16777216.0}) {
        EXPECT_THROW(Tools::CheckHydroDomain(params, {edge, 0}, 1), std::runtime_error);
        EXPECT_THROW(Tools::CheckHydroDomain(params, {0, edge}, 1), std::runtime_error);
    }
}

class HydroPresetRefusal {
public:
    ~HydroPresetRefusal() {
        if (!directory.empty()) {
            std::filesystem::remove_all(directory);
        }
    }

    template<typename T>
    void Refused(const std::string& setting,
                 T value,
                 T Systems::TerrainGenParams::*member,
                 const std::string& error) {
        Prepare();
        ASSERT_FALSE(directory.empty());
        // The loader now rejects these settings before materializing the parameters.
        // Exercise the independent pre-construction guards with the same typed input.
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.hydro_enabled = setting != "octaves";
        params.*member = value;
        try {
            Tools::CheckHydroDomain(params, {0, 0}, 64);
            WorldAnomalySweepTool::CheckTerrainQueryParameters(params);
            FAIL() << "accepted unsafe " << setting;
        } catch (const std::runtime_error& refusal) {
            EXPECT_EQ(refusal.what(), error);
        }
        CheckRefusal(setting, value);
    }

private:
    void Prepare() {
        // Refuse to exercise a hazardous preset if validation moves after construction.
        // This also makes the unfixed entry fail without allocating an erosion grid.
        std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                            "tools/world_anomaly_sweep.cpp");
        ASSERT_TRUE(input.good());
        const std::string source{std::istreambuf_iterator<char>(input), {}};
        const auto load = source.find("const auto loaded = LoadTerrainPreset(");
        ASSERT_NE(load, std::string::npos);
        const auto validation = source.find("Tools::CheckHydroDomain(", load);
        ASSERT_NE(validation, std::string::npos);
        ASSERT_LT(validation, source.find("const Systems::SHIELD_WorldSystem world(", load));
        const auto terrain = source.find("CheckTerrainQueryParameters(loaded.params)", load);
        ASSERT_NE(terrain, std::string::npos);
        ASSERT_LT(terrain, source.find("const Systems::SHIELD_WorldSystem world(", load));
        // Exclusively create an owned directory, with at most 64 collision retries.
        for (int attempt = 0; attempt < 64; ++attempt) {
            const auto candidate = std::filesystem::temp_directory_path() /
                                   (std::string("sweep-hydro-") +
                                    testing::UnitTest::GetInstance()->current_test_info()->name() +
                                    "-" + std::to_string(attempt));
            if (std::filesystem::create_directory(candidate)) {
                directory = candidate;
                return;
            }
        }
        FAIL() << "cannot create isolated preset directory";
    }

    void CheckRefusal(const std::string& setting, const nlohmann::json& value) {
        const auto preset = directory / "preset.json";
        const auto output = directory / "report.json";
        // The loader requires these terrain and cave fields; values follow the shipped default.
        nlohmann::json fields = {
            {"schema_rev", 6},
            {"generation_params",
             {{"terrain",
               {{"base_frequency", 0.01},
                {"base_amplitude", 34.0},
                {"octaves", 6},
                {"persistence", 0.5},
                {"lacunarity", 2.0},
                {"height_offset", 5.0},
                {"hydro", {{"enabled", setting != "octaves"}}}}},
              {"features", {{"caves_enabled", false}, {"cave_frequency", 0.02}}}}}};
        auto& terrain = fields["generation_params"]["terrain"];
        if (setting == "octaves") {
            terrain["octaves"] = value;
        } else {
            terrain["hydro"][setting] = value;
        }
        {
            std::ofstream stream(preset, std::ios::binary);
            stream << fields.dump();
            stream.close();
            ASSERT_TRUE(stream.good());
        }
        const auto loaded = LoadTerrainPreset(preset);
        ASSERT_FALSE(loaded.ok);
        ASSERT_EQ(loaded.errors.size(), 1u) << nlohmann::json(loaded.errors).dump();
        const std::string path = setting == "octaves" ? setting : "hydro." + setting;
        ASSERT_TRUE(loaded.errors.front().starts_with(
            "failed to resolve world preset: generation_params.terrain." + path + " must be "))
            << loaded.errors.front();
        // Cover stdout, an absent output and an existing output that must survive.
        for (const int mode : {0, 1, 2}) {
            if (mode == 2) {
                std::ofstream stream(output, std::ios::binary);
                stream << "existing report";
                stream.close();
                ASSERT_TRUE(stream.good());
            }
            struct Capture {
                std::ostringstream out, err;
                std::streambuf* saved_out = std::cout.rdbuf(out.rdbuf());
                std::streambuf* saved_err = std::cerr.rdbuf(err.rdbuf());
                ~Capture() {
                    std::cout.rdbuf(saved_out);
                    std::cerr.rdbuf(saved_err);
                }
            } capture;
            EXPECT_EQ(Cli({"sweep", "--seed", "0", "--samples-per-class", "1", "--extent-m", "64"},
                          preset,
                          mode == 0 ? std::filesystem::path{} : output),
                      1);
            EXPECT_TRUE(capture.out.str().empty());
            EXPECT_EQ(capture.err.str(),
                      "world anomaly sweep failed: cannot load terrain preset\n");
            if (mode == 2) {
                std::ifstream stream(output, std::ios::binary);
                EXPECT_EQ((std::string{std::istreambuf_iterator<char>(stream), {}}),
                          "existing report");
            } else {
                EXPECT_FALSE(std::filesystem::exists(output));
            }
        }
    }

    std::filesystem::path directory;
};

TEST(WorldAnomalySweep, CliRefusesExcessiveIterationsBeforeConstruction) {
    HydroPresetRefusal{}.Refused("iterations",
                                 10000,
                                 &Systems::TerrainGenParams::hydro_iterations,
                                 "hydro cell size or iterations outside supported domain");
}

TEST(WorldAnomalySweep, CliRefusesTooSmallCellSizeBeforeConstruction) {
    HydroPresetRefusal{}.Refused("cell_size_m",
                                 0x1p-40f,
                                 &Systems::TerrainGenParams::hydro_cell_size_m,
                                 "hydro cell size or iterations outside supported domain");
}

TEST(WorldAnomalySweep, CliRefusesNegativeParameterBeforeConstruction) {
    HydroPresetRefusal{}.Refused("talus_height",
                                 -1.0f,
                                 &Systems::TerrainGenParams::hydro_talus_height,
                                 "hydro parameter must be finite and nonnegative");
}

TEST(WorldAnomalySweep, CliRefusesInvalidRateBeforeConstruction) {
    HydroPresetRefusal{}.Refused("deposition",
                                 1.1f,
                                 &Systems::TerrainGenParams::hydro_deposition,
                                 "hydro rate outside finite unit interval");
}

TEST(WorldAnomalySweep, CliRefusesUnsafeHaloBeforeConstruction) {
    HydroPresetRefusal{}.Refused("cell_size_m",
                                 1e38f,
                                 &Systems::TerrainGenParams::hydro_cell_size_m,
                                 "hydro region and halo outside horizontal domain");
}

TEST(WorldAnomalySweep, CliRefusesUnboundedOctavesBeforeConstruction) {
    HydroPresetRefusal{}.Refused("octaves",
                                 2147483647,
                                 &Systems::TerrainGenParams::octaves,
                                 "unsupported terrain query parameters");
}

TEST(WorldAnomalySweep, CliUsageErrorsReturnTwoBeforeOpeningPreset) {
    EXPECT_EQ(Cli({"sweep"}), 2);
    EXPECT_EQ(Cli({"sweep", "--unknown"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "1e38"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--sampling-seed", "-1"}),
              2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--seed", "0"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--samples-per-class", "0"}),
              2);
    for (const auto& limit : {"0", "9", "1.5"}) {
        EXPECT_EQ(
            Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--thin-roof-voxels", limit}),
            2);
    }
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--extent-m", "nan"}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--out", ""}), 2);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0"}), 1);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--sampling-seed", "7"}), 1);
    EXPECT_EQ(Cli({"sweep", "--preset", "missing.json", "--seed", "0", "--sampling-seed", "-1"}),
              2);
}

TEST(WorldAnomalySweepWorld, Atlas424242HasNoFindings) {
    const auto preset =
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/default.json";
    std::ostringstream output;
    auto* previous = std::cout.rdbuf(output.rdbuf());
    const int status = Cli({"sweep", "--seed", "424242", "--fail-on-findings"}, preset);
    std::cout.rdbuf(previous);
    const auto report = nlohmann::json::parse(output.str());
    EXPECT_EQ(report.at("options").at("sampling_seed"), 1057593446);
    EXPECT_EQ(report.at("prop_anchors"), 20);
    // The biome scatter puts 15 to 63 props at each of these anchors, 646 in all, and none
    // reaches the limit of 64. The former uniform dressing had more than 900.
    EXPECT_GE(report.at("props_checked").get<int>(), 640);
    ASSERT_EQ(report.at("classes").size(), 5U);
    for (const auto& category : report.at("classes")) {
        EXPECT_EQ(category.at("selected"), 4) << category;
        EXPECT_EQ(category.at("finding_count"), 0) << category;
    }
    for (const auto& skip : report.at("skipped_classes")) {
        EXPECT_EQ(skip.at("class"), "volumetric_mesh") << skip;
    }
    EXPECT_TRUE(report.at("findings").empty()) << report.at("findings");
    EXPECT_EQ(status, 0);
}

TEST(WorldAnomalySweepWorld, AtlasRoofRevisionPreservesOldSavesAndLeavesTheMouthOpen) {
    auto loaded = LoadTerrainPreset(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                    "worlds/atlas/presets/default.json");
    ASSERT_TRUE(loaded.ok);
    for (const int revision : {3, 4}) {
        loaded.params.surface_sampling_revision = revision;
        const Systems::SHIELD_WorldSystem world(nullptr, nullptr, loaded.params, 424242);
        const auto scope = world.acquire_worldgen_sample_scope();
        const auto density = [&](float y) {
            return world.get_density_at({-3592.200f, y, 3940.174f});
        };
        EXPECT_GT(density(-14.8f), 0) << revision;
        EXPECT_LT(density(-15.1f), 0) << revision;
        EXPECT_EQ(density(-16.9f) < 0, revision == 4);
    }
}

TEST(WorldAnomalySweepWorld, AtlasPropsAvoidStampedColumns) {
    const auto loaded = LoadTerrainPreset(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "worlds/atlas/presets/default.json");
    ASSERT_TRUE(loaded.ok);
    const Systems::SHIELD_WorldSystem world(nullptr, nullptr, loaded.params, 424242);
    const auto scope = world.acquire_worldgen_sample_scope();
    ASSERT_TRUE(world.StructureOccupiesSurfaceCell(4072, 3958));
    const auto placements = WorldAnomalySweepTool::DressingProps(world, 4050, 3942.042);
    ASSERT_FALSE(placements.empty());
    for (const auto& prop : placements)
        EXPECT_FALSE(std::floor(prop.x) == 4072 && std::floor(prop.z) == 3958);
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

// Keep the CTest workload independent of the full horizon scatter. Other tests
// exercise its shipping adapter and injected anchor errors separately.
TEST(WorldAnomalySweepWorld, FixedBudgetVoxelSweepRepeatsBytesAndVariesPointsBySeed) {
    if (!spdlog::get("LUMINUMBRA")) {
        spdlog::register_logger(std::make_shared<spdlog::logger>(
            "LUMINUMBRA", std::make_shared<spdlog::sinks::null_sink_mt>()));
    }
    const auto loaded = LoadTerrainPreset(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "worlds/atlas/presets/flat_lands.json");
    ASSERT_TRUE(loaded.ok);
    const auto run = [&](int seed) {
        auto options = TestOptions();
        options.seed = seed;
        const Systems::SHIELD_WorldSystem world(nullptr, nullptr, loaded.params, seed);
        const auto probes = ProbeDigest(world);
        const auto water = world.debug_water_state_hash();
        const auto scope = world.acquire_worldgen_sample_scope();
        std::size_t chunks = 0;
        const auto report = WorldAnomalySweepTool::RunVoxelSweep(
            MakeSweepSource(world), options, [&](Chunk& chunk) {
                world.GenerateChunkData(chunk);
                ++chunks;
            });
        EXPECT_GE(chunks, 4U);
        EXPECT_LE(chunks, 4 * report.classes.size());
        EXPECT_EQ(ProbeDigest(world), probes);
        EXPECT_EQ(world.debug_water_state_hash().hash, water.hash);
        return WorldAnomalySweepTool::VoxelSweepJson(report, loaded.preset_content_hash);
    };
    const auto first = run(7);
    const auto same = run(7);
    const auto other = run(8);
    EXPECT_EQ(first, same);
    const auto document = nlohmann::json::parse(first);
    EXPECT_FALSE(document.at("build").get<std::string>().empty());
    EXPECT_EQ(document.at("preset_content_hash"), loaded.preset_content_hash);
    const auto points = [](const nlohmann::json& json) {
        auto samples = nlohmann::json::array();
        for (const auto& category : json.at("classes")) {
            samples.push_back(category.at("samples"));
        }
        return samples;
    };
    EXPECT_EQ(points(document), points(nlohmann::json::parse(same)));
    EXPECT_NE(points(document), points(nlohmann::json::parse(other)));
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
