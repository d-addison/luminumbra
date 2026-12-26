#include "FarWaterDiagnostics.h"

#include "../support/UniqueTempPath.h"
#include "luminumbra_client/rendering/FarLodSystem.h"
#include "luminumbra_client/rendering/FarWorldSessionLimits.h"
#include "luminumbra_common/world/FarVolumeRuntime.h"
#include "luminumbra_common/world/FarWorldAuthorityProducer.h"
#include "luminumbra_common/world/MarchingCubes.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "luminumbra_common/world/WorldStreamingState.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::WaterAudit;
using namespace Luminumbra::World;

// A wet row and a wet column meet across a dry corner. The centre of the dry
// simulation cell is uphill (bed 12, zero depth), but the drawn node is only 9.
class Bank final : public FarWorldWaterObservation {
public:
    std::uint64_t content_identity() const noexcept override {
        return 42;
    }
    FarWorldWaterCapability WaterCapability() const noexcept override {
        return FarWorldWaterCapability::Wet;
    }
    std::optional<FarWorldWaterSample> WaterSample(std::int64_t x, std::int64_t z) const override {
        const bool wet = z == 0 || (x == 0 && z >= 8);
        return FarWorldWaterSample{wet, x == 0 && z == 4 ? 12.0f : 10.0f};
    }
};

void BuildBank(std::int64_t tx, Patch& patch) {
    FarVolumeRenderMesh terrain;
    const std::int64_t bottom = tx < 0 ? -32 : -16;
    terrain.request = {{1, tx, 0}, {bottom, 32}, 42};
    terrain.origin_meters = {tx * 512, bottom, 0};
    terrain.sampled_max_meters = {(tx + 1) * 512, 32, 512};
    for (int z = 0; z <= 512; z += 4) {
        for (int x = 0; x <= 512; x += 4) {
            const bool shared = terrain.origin_meters.x + x == 0;
            const double y = z == 0 || (shared && z >= 8) ? 8.0 : (shared ? 9.0 : 13.0);
            FarTileVertex vertex;
            const FarVolumeVector local{
                static_cast<double>(x), y - static_cast<double>(bottom), static_cast<double>(z)};
            ASSERT_TRUE(EncodeFarTileVertex(local, {0, 1, 0}, 1, 512, vertex));
            terrain.vertices.push_back(vertex);
        }
    }
    constexpr auto offsets = std::to_array<std::uint32_t>({0, 129, 1, 1, 129, 130});
    for (std::uint32_t z = 0; z < 128; ++z) {
        for (std::uint32_t x = 0; x < 128; ++x) {
            for (const auto offset : offsets) {
                terrain.indices.push_back(z * 129 + x + offset);
            }
        }
    }
    // A retained but unreferenced high vertex cannot hide the hanging corner.
    FarTileVertex unused;
    const FarVolumeVector isolated{tx < 0 ? 512.0 : 0.0, 16.0 - static_cast<double>(bottom), 4};
    ASSERT_TRUE(EncodeFarTileVertex(isolated, {0, 1, 0}, 1, 512, unused));
    terrain.vertices.push_back(unused);
    terrain.terrain_indices = terrain.indices.size();
    terrain.terrain_content = FarVolumeContent::Mixed;
    terrain.content = FarVolumeContent::Mixed;
    const Bank source;
    FarVolumeMemoryPool pool(4 * 1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    FarVolumeRenderMesh combined;
    ASSERT_TRUE(BuildFarWorldWaterMesh(terrain,
                                       source,
                                       {false, 10, 12},
                                       {kFarWorldWaterSamples,
                                        kFarWorldWaterCells,
                                        2 * kFarWorldWaterSamples,
                                        12 * kFarWorldWaterCells,
                                        2 * 1024 * 1024},
                                       {&pool, &retained, nullptr},
                                       combined));
    ASSERT_EQ(combined.water_indices, (128u + 127u) * 6);
    auto result = ReadLadder(combined, source);
    if (!result) {
        FAIL() << "Cannot read the constructed bank";
    }
    patch = std::move(*result);
}

TEST(FarWaterShore, DryBedMeetsDrawnGroundAndOrdinaryBankKeepsItsIntersection) {
    std::array<Patch, 2> patches;
    ASSERT_NO_FATAL_FAILURE(BuildBank(-1, patches.front()));
    ASSERT_NO_FATAL_FAILURE(BuildBank(0, patches.back()));
    const auto report = Inspect(patches);
    ASSERT_EQ(report.observed_above_ground.size(), 4u);
    for (const auto& issue : report.observed_above_ground) {
        EXPECT_EQ(issue.at, (Point{0, 4}));
        EXPECT_EQ(issue.meters, 3.0);
    }
    EXPECT_EQ(report.shore, 510u);
    EXPECT_EQ(report.emitted, report.shore);
    EXPECT_EQ(report.missing_ground, 0u);
    EXPECT_TRUE(report.exposed.empty());
    EXPECT_TRUE(report.buried.empty());
    EXPECT_TRUE(report.edges.empty());

    for (std::size_t z = 0; z < 128; ++z) {
        SCOPED_TRACE(z);
        const auto& left = patches.front().cells.at(z * 128 + 127);
        const auto& right = patches.back().cells.at(z * 128);
        ASSERT_EQ(left.corners, 15u);
        ASSERT_EQ(right.corners, 15u);
        EXPECT_EQ(left.water[1], right.water[0]);
        EXPECT_EQ(left.water[3], right.water[2]);
        EXPECT_EQ(left.water[1], z == 1 ? 9.0 : 10.0);
        EXPECT_EQ(left.water[3], z == 0 ? 9.0 : 10.0);
    }
    // On a normal bank the original level spans the entire cell. The ground
    // rises from 8 to 13 and meets it 2/5 of the way along each edge.
    const auto& ordinary = patches.back().cells.at(1);
    EXPECT_EQ(ordinary.corners, 15u);
    for (double height : ordinary.water) {
        EXPECT_EQ(height, 10.0);
    }
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& bed = patches.back().samples.at(1 + i).ground;
        const auto& bank = patches.back().samples.at(130 + i).ground;
        if (!bed || !bank) {
            FAIL() << "Missing terrain along the ordinary bank";
        }
        EXPECT_GT(ordinary.water[i], *bed);
        EXPECT_LT(ordinary.water[i + 2], *bank);
        EXPECT_DOUBLE_EQ(std::lerp(*bed, *bank, 0.4),
                         std::lerp(ordinary.water[i], ordinary.water[i + 2], 0.4));
    }
}

TEST(FarWaterDiagnostics, ListsEachOffendingCellAndDistinguishesInteriorTears) {
    Patch patch;
    ASSERT_NO_FATAL_FAILURE(BuildBank(-1, patch));
    // Recreate the old exposed tip, bury one neighbouring wet vertex and
    // separate coincident vertices of adjacent cells without changing the flags.
    patch.cells.at(127).water[3] = 12;
    patch.samples.at(1).ground = 11;
    patch.cells.front().water[1] = 9;
    const auto report = Inspect({&patch, 1});
    ASSERT_EQ(report.exposed.size(), 1u);
    EXPECT_EQ(report.exposed.front().cell, (Point{-4, 0}));
    EXPECT_EQ(report.exposed.front().at, (Point{0, 4}));
    EXPECT_EQ(report.exposed.front().meters, 3);
    ASSERT_EQ(report.buried.size(), 2u);
    EXPECT_EQ(report.buried.front().at, (Point{-508, 0}));
    EXPECT_EQ(report.buried.front().meters, 2);
    EXPECT_EQ(report.buried.back().meters, 1);
    ASSERT_EQ(report.edges.size(), 2u);
    EXPECT_EQ(report.edges.front().at, (Point{-508, 0}));
    EXPECT_EQ(report.edges.front().meters, 1);
    EXPECT_FALSE(report.edges.front().wetness);
    EXPECT_EQ(report.edges.back().at, (Point{0, 4}));
    EXPECT_EQ(report.edges.back().meters, 3);
}

TEST(FarWaterDiagnostics, ChecksFineVerticesBetweenCoarseEndpointsOnBothAxes) {
    for (const bool along_z : {false, true}) {
        // The fine patch spans only the second half of the coarse border.
        std::array<Patch, 2> patches;
        auto& fine = patches.front();
        auto& coarse = patches.back();
        fine.origin = along_z ? Point{-8, 8} : Point{8, -8};
        fine.step = 4;
        coarse.step = 8;
        for (auto& patch : patches) {
            patch.side = 3;
            patch.samples.resize(9, {true, 1, {}});
            patch.cells.resize(4, {std::to_array<double>({5, 5, 5, 5}), 15});
        }
        EXPECT_TRUE(Inspect(patches).edges.empty());
        const auto middle = along_z ? 5u : 7u;
        fine.samples[middle].wet = false;
        fine.samples[middle].ground = 9;
        const auto wet_only = Inspect(patches);
        ASSERT_EQ(wet_only.edges.size(), 2u);
        EXPECT_TRUE(wet_only.edges.front().wetness);
        EXPECT_EQ(wet_only.edges.front().meters, 0);
        fine.cells[along_z ? 1u : 2u].water[3] = 8;
        fine.cells.back().water[along_z ? 1u : 2u] = 8;
        const auto report = Inspect(patches);
        ASSERT_EQ(report.edges.size(), 2u);
        for (const auto& edge : report.edges) {
            EXPECT_EQ(edge.at, (along_z ? Point{0, 12} : Point{12, 0}));
            EXPECT_EQ(edge.meters, 3);
            EXPECT_TRUE(edge.wetness);
        }
    }
}

TEST(FarWaterDiagnostics, LegacySeaUsesWaterBitAndBothDrawOffsets) {
    FarLodTile tile;
    tile.rx = -1;
    tile.tier = FarLodTier::F2;
    tile.samples_per_side = FarLodSamplesPerSide(tile.tier);
    tile.height_q.assign(tile.sample_count(), QuantizeFarLodHeight(SEA_LEVEL + 1));
    tile.height_q.front() = QuantizeFarLodHeight(SEA_LEVEL - 1);
    tile.material.assign(tile.sample_count(), 1);
    tile.flags.assign(tile.sample_count(), kFarLodSampleFlagEdited);
    tile.flags.front() |= kFarLodSampleFlagWater;
    FarLodRegionMesh ground, ocean;
    MarchingCubes::GenerateFarLodRegionMesh(tile, ground);
    BuildFarLodWaterSheet(tile, ocean);
    ASSERT_EQ(ocean.indices.size(), 6u);
    // Deliberately sink the wet corner and lift its dry neighbour in the drawn mesh.
    for (auto& vertex : ocean.vertices) {
        if (vertex.position.z == 0) {
            vertex.position.y += vertex.position.x == 0 ? -2.0f : 2.0f;
        }
    }
    const auto patch = ReadLegacy(tile, ground, ocean, tile.flags);
    if (!patch) {
        FAIL() << "Cannot read the constructed sea cell";
    }
    const auto report = Inspect({&*patch, 1});
    EXPECT_EQ(report.shore, 1u);
    ASSERT_EQ(report.exposed.size(), 1u);
    ASSERT_EQ(report.buried.size(), 1u);
    EXPECT_EQ(report.exposed.front().at, (Point{-504, 0}));
    EXPECT_EQ(report.buried.front().at, (Point{-512, 0}));
    const double lift = FarLodSystem::kFarDepthBiasMeters - FarLodSystem::kFarWaterDepthBiasMeters;
    EXPECT_EQ(report.exposed.front().meters, 1 + lift);
    EXPECT_EQ(report.buried.front().meters, 1 - lift);
}

using Generator = Systems::SHIELD_WorldSystem;
using Producer = FarWorldAuthorityProducer;
using Save = Persistence::WorldSaveService;

void BuildLadder(const std::shared_ptr<const Generator>& generator,
                 Producer& producer,
                 const FarWorldSessionQualificationLimits& limits,
                 const FarVolumeTileKey& key,
                 Patch& patch) {
    SCOPED_TRACE(key.tier);
    constexpr auto caves = kDefaultFarWorldCavePolicy;
    constexpr auto numeric = FarVolumeNumericProfile::RawFloat;
    constexpr int resolution = 16; // shipping high-resolution water, one metre per cell
    const Producer::FrozenPolicy policy{
        WorldFarVolumeIdentity(*generator, caves, numeric, resolution), caves, numeric, resolution};
    ASSERT_NE(policy.pristine_identity, 0u);
    auto columns = producer.retain_coverage_columns(generator);
    ASSERT_TRUE(columns);
    ASSERT_TRUE(producer.start_coverage(generator, {key, {}}, policy, limits.sampling).ok());
    FarVolumeRequest request;
    while (producer.frozen_active()) {
        const auto step = producer.pump_coverage(limits.operations_per_pump, request);
        ASSERT_TRUE(step.result.ok()) << static_cast<int>(step.result.capture);
        ASSERT_GT(step.work, 0u);
    }
    ASSERT_EQ(request.key, key);
    FarTileKey tile;
    ASSERT_TRUE(ToFarTileKey(key, tile));
    const auto pool = limits.source.memory;
    std::shared_ptr<const FarFrozenObservation> image;
    ASSERT_TRUE(producer.start_frozen(generator, request, policy, limits.sampling, pool).ok());
    while (producer.frozen_active()) {
        const auto step = producer.pump_frozen(limits.operations_per_pump, image);
        ASSERT_TRUE(step.result.ok()) << static_cast<int>(step.result.capture);
        ASSERT_GT(step.work, 0u);
    }
    ASSERT_TRUE(image);
    const FarWorldFrozenWaterObservation source(image, tile);
    const auto bound = source.WaterBound(tile);
    if (!bound) {
        FAIL() << "Missing water bound for captured tile";
    }
    const auto& queue = limits.rendering.residency.queues.at(key.tier - 1);
    const auto& mesh = queue.compilation.mesh;
    FarVolumeCompilation compilation;
    FarVolumeFacadeFailure failure;
    request.field_identity = image->content_identity();
    ASSERT_TRUE(CompileFarVolumeSpan(
        request, image->Authority(tile.tier), queue.compilation, compilation, &failure))
        << static_cast<int>(failure.code) << ' ' << static_cast<int>(failure.mesh);
    FarVolumeMemoryLease ground_charge(*pool), sheet_charge(*pool);
    FarVolumeRenderMesh ground, combined;
    ASSERT_TRUE(AdaptFarVolumeRenderMesh(compilation.mesh,
                                         queue.max_converted_bytes,
                                         {pool.get(), &ground_charge, nullptr},
                                         ground));
    ASSERT_FALSE(ground.indices.empty());
    const FarWorldWaterLimits water_limits{kFarWorldWaterSamples,
                                           kFarWorldWaterCells,
                                           mesh.max_vertices,
                                           mesh.max_indices,
                                           queue.max_converted_bytes};
    FarWorldWaterError error{};
    ASSERT_TRUE(BuildFarWorldWaterMesh(ground,
                                       source,
                                       *bound,
                                       water_limits,
                                       {pool.get(), &sheet_charge, nullptr},
                                       combined,
                                       &error))
        << static_cast<int>(error);
    auto result = ReadLadder(combined, source);
    if (!result) {
        FAIL() << "Cannot read the frozen tile and its water mesh";
    }
    patch = std::move(*result);
}

void BuildLegacy(const Generator& generator, FarLodTier tier, int rx, Patch& sea, Patch& inland) {
    const auto hash = ComputeTerrainParamsHash(generator.get_params(), generator.get_seed());
    const auto tile = BuildPristineFarLodTile(generator, tier, rx, 0, hash);
    FarLodRegionMesh ground, ocean, river;
    MarchingCubes::GenerateFarLodRegionMesh(tile, ground);
    ASSERT_FALSE(ground.indices.empty());
    BuildFarLodWaterSheet(tile, ocean);
    std::vector<u8> flags;
    AppendFarLodInlandWater(generator, tile, river, &flags);
    auto sea_patch = ReadLegacy(tile, ground, ocean, tile.flags);
    auto inland_patch = ReadLegacy(tile, ground, river, flags);
    if (!sea_patch || !inland_patch) {
        FAIL() << "Cannot read the legacy tile and its two sheets";
    }
    sea = std::move(*sea_patch);
    inland = std::move(*inland_patch);
}

void PrintReport(const char* preset, std::string_view sheet, const Report& report) {
    std::cout << "water seed=424242 preset=" << preset << " sheet=" << sheet
              << (sheet == "ladder" ? " V1(0,0)+V2(-1,0)" : " F1(0,0)+F2(-1,0)")
              << " emitted=" << report.emitted << " shore=" << report.shore
              << " corners_without_ground=" << report.missing_ground
              << " shared_segments=" << report.shared_segments << " wetness_disagreements="
              << std::ranges::count_if(report.edges, &EdgeDifference::wetness) << '\n';
    const auto print = [](const char* name, const auto& issues) {
        const auto shore =
            std::ranges::count_if(issues, [](const auto& issue) { return issue.shore; });
        std::cout << "  " << name << " count=" << issues.size() << " at_shore=" << shore;
        const auto worst =
            std::ranges::max_element(issues, {}, [](const auto& issue) { return issue.meters; });
        if (worst != issues.end()) {
            std::cout << " worst_m=" << worst->meters << " at_xz=(" << worst->at.x << ','
                      << worst->at.z << ") cell_xz=(" << worst->cell.x << ',' << worst->cell.z
                      << ')';
        }
        std::cout << '\n';
        for (const auto& issue : issues) {
            std::cout << "    cell_xz=(" << issue.cell.x << ',' << issue.cell.z << ')';
            if constexpr (requires { issue.neighbour; }) {
                std::cout << " neighbour_xz=(" << issue.neighbour.x << ',' << issue.neighbour.z
                          << ") wetness=" << issue.wetness;
            }
            std::cout << " shore=" << issue.shore << " at_xz=(" << issue.at.x << ',' << issue.at.z
                      << ") delta_m=" << issue.meters << '\n';
        }
    };
    print("dry_above_ground", report.exposed);
    print("edge_disagreement", report.edges);
    print("wet_below_ground", report.buried);
    if (sheet == "ladder") {
        print("observed_dry_bed_above_ground", report.observed_above_ground);
    }
}

void ReportPreset(const char* name) {
    const std::filesystem::path root(LUMINUMBRA_SOURCE_ROOT);
    const auto path = root / "worlds/atlas/presets" / (std::string(name) + ".json");
    const auto preset = world::LoadTerrainPreset(path, root / "data");
    ASSERT_TRUE(preset.ok) << path.string();
    const std::shared_ptr<const Generator> generator =
        std::make_shared<Generator>(nullptr, nullptr, preset.params, 424242);
    std::array<Patch, 2> sea, inland;
    ASSERT_NO_FATAL_FAILURE(BuildLegacy(*generator, FarLodTier::F1, 0, sea[0], inland[0]));
    ASSERT_NO_FATAL_FAILURE(BuildLegacy(*generator, FarLodTier::F2, -1, sea[1], inland[1]));
    PrintReport(name, "legacy_sea", Inspect(sea));
    PrintReport(name, "legacy_inland", Inspect(inland));

    // An empty committed save exercises the real fallback to the generated water
    // grid. The two tiers touch along x=0 for 512 m, including negative coordinates.
    const TestSupport::ScopedTempFile save("shore_", ".tmp");
    const auto directory = save.Path().parent_path();
    ASSERT_TRUE(Save{}.save_world(WorldStreamingState{}, directory));
    auto limits = FarWorldSessionLimits([](const void*) noexcept -> std::uint64_t { return 0; });
    // No resident or parked chunks. Avoid preallocating a full streaming index.
    limits.source.index_records = Producer::kSlots;
    limits.source.memory = std::make_shared<FarVolumeMemoryPool>(256ull * 1024 * 1024);
    Producer producer(limits.source);
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(directory, limits.capture.read, error)) << error;
    ASSERT_TRUE(producer.configure_capture(limits.capture));
    constexpr auto keys = std::to_array<FarVolumeTileKey>({{1, 0, 0}, {2, -1, 0}});
    std::array<Save::AuthorityWindow, keys.size()> windows{};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        ASSERT_TRUE(Producer::source_window(keys[i], windows[i]));
    }
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().latest_ready);

    std::array<Patch, keys.size()> ladder;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(BuildLadder(generator, producer, limits, keys[i], ladder[i]));
    }
    PrintReport(name, "ladder", Inspect(ladder));
}

TEST(FarWaterDiagnostics, ReportAtlasShorelines) {
    constexpr auto presets =
        std::to_array<const char*>({"default", "amplified", "mountains", "archipelago"});
    for (const auto* name : presets) {
        SCOPED_TRACE(name);
        EXPECT_NO_FATAL_FAILURE(ReportPreset(name));
    }
}

} // namespace
