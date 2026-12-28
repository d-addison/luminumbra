#include <gtest/gtest.h>

#include "../fixtures/TerrainFixtureParams.h"
#include "../support/GameSessionTestWorld.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CropLifecycleComponents.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/IoExecutor.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/PhaseScheduler.h"
#include "luminumbra_common/core/WaterSeedInputs.h"
#include "luminumbra_common/persistence/SavedInputFile.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/RegionalWater.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "nlohmann/json.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <initializer_list>
#include <iostream>
#include <latch>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Systems;

void FillWater(Chunk& chunk, int resolution, std::int32_t depth = 1000) {
    chunk.has_water_sim.store(true);
    chunk.current_water_resolution.store(resolution);
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    chunk.water_depth_mm.assign(cells, depth);
    chunk.water_bed_mm.assign(cells, 1000);
    chunk.water_edge_flux.assign(2 * cells, 0);
    chunk.water_level_data.assign(cells, 2.0f);
}

std::int64_t Mass(const Chunk& chunk) {
    return std::accumulate(
        chunk.water_depth_mm.begin(), chunk.water_depth_mm.end(), std::int64_t{0});
}

auto Snapshot(const Chunk& chunk) {
    return std::make_tuple(chunk.water_depth_mm,
                           chunk.water_edge_flux,
                           chunk.water_src_mm,
                           chunk.water_level_data,
                           chunk.is_water_sleeping.load(),
                           chunk.water_mesh_generated.load(),
                           chunk.water_mesh_dirty_ticks,
                           chunk.max_water_delta_last_tick,
                           chunk.is_water_state_dirty(),
                           chunk.has_water_authority(),
                           chunk.water_revision());
}

TEST(RegionalWater, PitRimDischargeScalesByFrontWidthForInteriorsAndSharedFaces) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    struct EdgeCase {
        const char* name;
        std::int32_t depth;
        bool flat_bed;
        std::int32_t medium_head, high_head;
        std::int32_t medium_momentum, high_momentum;
        std::int32_t medium_flux, high_flux;
    };
    // A 4096 mm drop makes both acceleration and friction exact integers. An 8-cell
    // Medium front and a 16-cell High front are each 16 m wide. For an unlimited rim,
    // 200*8*4 == 400*16*1 mm*m^2; the old squared rim gain instead gave 800 at High.
    const std::array cases{
        EdgeCase{"rim", 2000, false, 4096, 4096, 0, 0, 200, 400},
        EdgeCase{"carried momentum", 2000, false, 4096, 4096, 64, 128, 250, 500},
        EdgeCase{"opposed momentum", 2000, false, 4096, 4096, -512, -1024, -200, -400},
        EdgeCase{"touching columns", 4096, false, 4096, 4096, 0, 0, 200, 400},
        EdgeCase{"submerged rim", 4097, false, 4096, 4096, 0, 0, 200, 800},
        EdgeCase{"donor limited", 32, false, 4096, 4096, 0, 0, 32, 32},
        EdgeCase{"dry", 0, false, 4096, 4096, 0, 0, 0, 0},
        EdgeCase{"smooth slope", 2000, true, 2048, 1024, 0, 0, 100, 200},
        EdgeCase{"level", 2000, true, 0, 0, 0, 0, 0, 0}};

    const auto check_edge = [&](const EdgeCase& edge_case,
                                int resolution,
                                bool shared,
                                bool is_x,
                                bool reverse,
                                WaterKernels::OverflowPolicy policy) {
        SCOPED_TRACE(::testing::Message()
                     << edge_case.name << " res=" << resolution << " shared=" << shared << " x="
                     << is_x << " reverse=" << reverse << " policy=" << static_cast<int>(policy));
        Chunk owner({-1, 0, -1}), neighbor(is_x ? IVec3(0, 0, -1) : IVec3(-1, 0, 0));
        FillWater(owner, resolution, edge_case.depth);
        FillWater(neighbor, resolution, edge_case.depth);
        const auto head = resolution == 8 ? edge_case.medium_head : edge_case.high_head;
        const auto momentum = resolution == 8 ? edge_case.medium_momentum : edge_case.high_momentum;
        const auto expected = resolution == 8 ? edge_case.medium_flux : edge_case.high_flux;
        const int sign = reverse ? -1 : 1;
        const int edge_axis = shared ? resolution - 1 : resolution / 2 - 1;
        for (int z = 0; z < resolution; ++z) {
            for (int x = 0; x < resolution; ++x) {
                const auto cell = static_cast<std::size_t>(z * resolution + x);
                const bool upper = shared || (is_x ? x : z) <= edge_axis;
                for (Chunk* chunk : {&owner, &neighbor}) {
                    const bool high_side = (chunk == &owner && upper) != reverse;
                    if (edge_case.flat_bed) {
                        chunk->water_bed_mm[cell] = 10000;
                        chunk->water_depth_mm[cell] = edge_case.depth + (high_side ? head : 0);
                    } else {
                        chunk->water_bed_mm[cell] = high_side ? 10000 : 10000 - head;
                    }
                }
            }
        }
        for (int t = 0; t < resolution; ++t) {
            const auto cell = static_cast<std::size_t>(is_x ? t * resolution + edge_axis
                                                            : edge_axis * resolution + t);
            owner.water_edge_flux[2 * cell + (is_x ? 0u : 1u)] = sign * momentum;
        }
        const auto before = Mass(owner) + Mass(neighbor);
        const auto result = shared ? WaterKernels::StepSharedFace(owner, neighbor, is_x, policy)
                                   : WaterKernels::StepInterior(owner, shield, {}, policy);
        ASSERT_TRUE(result.applied);
        EXPECT_FALSE(result.saturated);
        EXPECT_EQ(result.source_mm, 0);
        EXPECT_EQ(result.sink_mm, 0);
        EXPECT_EQ(Mass(owner) + Mass(neighbor), before);
        std::int64_t transferred = 0;
        for (int t = 0; t < resolution; ++t) {
            const auto cell = static_cast<std::size_t>(is_x ? t * resolution + edge_axis
                                                            : edge_axis * resolution + t);
            const auto flux = owner.water_edge_flux[2 * cell + (is_x ? 0u : 1u)];
            EXPECT_EQ(flux, sign * expected);
            transferred += static_cast<std::int64_t>(sign) * flux;
        }
        const std::int64_t cell_area = (16 / resolution) * (16 / resolution);
        EXPECT_EQ(transferred * cell_area,
                  static_cast<std::int64_t>(expected) * resolution * cell_area);
        if (edge_case.high_flux == 2 * edge_case.medium_flux) {
            EXPECT_EQ(transferred * cell_area,
                      static_cast<std::int64_t>(edge_case.medium_flux) * 8 * 4);
        }
    };
    for (const auto& edge_case : cases) {
        for (const int resolution : {8, 16}) {
            for (const bool shared : {false, true}) {
                for (const bool is_x : {false, true}) {
                    for (const bool reverse : {false, true}) {
                        for (const auto policy : {WaterKernels::OverflowPolicy::Refuse,
                                                  WaterKernels::OverflowPolicy::Saturate}) {
                            check_edge(edge_case, resolution, shared, is_x, reverse, policy);
                        }
                    }
                }
            }
        }
    }
}

TEST(RegionalWater, MissingAndPartialFluxReplacementPublishWaterChanges) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const bool partial : {false, true}) {
        SCOPED_TRACE(partial);
        Chunk chunk({0, 0, 0});
        FillWater(chunk, 8, 0);
        chunk.water_edge_flux.assign(partial ? 127u : 0u, 0);
        const auto before = Snapshot(chunk);
        EXPECT_FALSE(WaterKernels::StepInterior(chunk, shield, {}).applied);
        EXPECT_EQ(Snapshot(chunk), before);
        ASSERT_TRUE(
            WaterKernels::StepInterior(
                chunk, shield, {.finite_hydrology = true}, WaterKernels::OverflowPolicy::Saturate)
                .applied);
        EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(64, 0));
        EXPECT_EQ(chunk.water_edge_flux, std::vector<std::int32_t>(128, 0));
        EXPECT_TRUE(chunk.is_water_state_dirty());
        EXPECT_TRUE(chunk.is_voxel_data_dirty());
        EXPECT_EQ(chunk.water_revision(), 1u);
    }
}

TEST(RegionalWater, MaximalDirtyTickCounterInvalidatesWithoutOverflow) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const auto policy :
         {WaterKernels::OverflowPolicy::Refuse, WaterKernels::OverflowPolicy::Saturate}) {
        for (const int initial_ticks :
             {std::numeric_limits<int>::max() - 1, std::numeric_limits<int>::max()}) {
            for (const std::int32_t rain_mm : {0, 1, 2}) {
                SCOPED_TRACE(::testing::Message() << initial_ticks << " rain=" << rain_mm
                                                  << " policy=" << static_cast<int>(policy));
                Chunk chunk({0, 0, 0});
                FillWater(chunk, 8);
                chunk.water_mesh_generated.store(true);
                chunk.water_mesh_dirty_ticks = initial_ticks;

                const auto result =
                    WaterKernels::StepInterior(chunk, shield, {.rain_mm = rain_mm}, policy);

                ASSERT_TRUE(result.applied);
                ASSERT_EQ(chunk.water_depth_mm.front(), 1000 + rain_mm);
                const bool invalidated = rain_mm > 1;
                EXPECT_EQ(result.water_mesh_invalidated, invalidated);
                EXPECT_EQ(chunk.water_mesh_generated.load(), !invalidated);
                EXPECT_EQ(chunk.water_mesh_dirty_ticks, invalidated ? 0 : initial_ticks);
            }
        }
    }
}

TEST(RegionalWater, DirtyTickCounterPreservesRemeshCadence) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const auto policy :
         {WaterKernels::OverflowPolicy::Refuse, WaterKernels::OverflowPolicy::Saturate}) {
        for (int initial_ticks = 0; initial_ticks <= 16; ++initial_ticks) {
            for (const std::int32_t rain_mm : {0, 1, 2}) {
                SCOPED_TRACE(::testing::Message() << initial_ticks << " rain=" << rain_mm
                                                  << " policy=" << static_cast<int>(policy));
                Chunk chunk({0, 0, 0});
                FillWater(chunk, 8);
                chunk.water_mesh_generated.store(true);
                chunk.water_mesh_dirty_ticks = initial_ticks;

                const auto result =
                    WaterKernels::StepInterior(chunk, shield, {.rain_mm = rain_mm}, policy);

                ASSERT_TRUE(result.applied);
                ASSERT_EQ(chunk.water_depth_mm.front(), 1000 + rain_mm);
                const bool dirty = rain_mm > 1;
                const bool invalidated = dirty && initial_ticks >= 14;
                const int expected_ticks =
                    invalidated ? 0 : initial_ticks + static_cast<int>(dirty);
                EXPECT_EQ(result.water_mesh_invalidated, invalidated);
                EXPECT_EQ(chunk.water_mesh_generated.load(), !invalidated);
                EXPECT_EQ(chunk.water_mesh_dirty_ticks, expected_ticks);
            }
        }
    }
}

TEST(RegionalWater, InteriorAndSeamsConserveRandomizedSignedCoordinateGrids) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    std::mt19937 random(std::mt19937::result_type{7123});
    std::uniform_int_distribution<std::int32_t> depth(0, 100000), bed(-5000, 5000);
    for (const int resolution : {2, 4, 8, 16, 32}) {
        for (const bool is_x : {false, true}) {
            Chunk owner({-2, 0, -3}), neighbor(is_x ? IVec3(-1, 0, -3) : IVec3(-2, 0, -2));
            FillWater(owner, resolution);
            FillWater(neighbor, resolution);
            for (int step = 0; step < 12; ++step) {
                for (Chunk* chunk : {&owner, &neighbor}) {
                    for (std::size_t i = 0; i < chunk->water_depth_mm.size(); ++i) {
                        chunk->water_depth_mm[i] = depth(random);
                        chunk->water_bed_mm[i] = bed(random);
                    }
                }
                const auto before = Mass(owner) + Mass(neighbor);
                const auto a =
                    WaterKernels::StepInterior(owner, shield, {.rain_mm = 3, .evap_mm = 2});
                const auto b =
                    WaterKernels::StepInterior(neighbor, shield, {.rain_mm = 3, .evap_mm = 2});
                ASSERT_TRUE(a.applied && b.applied);
                EXPECT_EQ(a.cells_visited, owner.water_depth_mm.size());
                EXPECT_EQ(b.cells_visited, neighbor.water_depth_mm.size());
                EXPECT_EQ(a.depth_before + a.source_mm, a.depth_after + a.sink_mm);
                EXPECT_EQ(b.depth_before + b.source_mm, b.depth_after + b.sink_mm);
                const auto seam = WaterKernels::StepSharedFace(owner, neighbor, is_x);
                ASSERT_TRUE(seam.applied);
                EXPECT_EQ(seam.cells_visited, static_cast<std::size_t>(resolution));
                EXPECT_EQ(seam.depth_before, seam.depth_after);
                EXPECT_EQ(before + a.source_mm + b.source_mm,
                          Mass(owner) + Mass(neighbor) + a.sink_mm + b.sink_mm);
            }
        }
    }
}

TEST(RegionalWater, SourceAndDestinationOverflowRefuseBeforeMutationOrMatchLegacySaturation) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    constexpr auto maximum = std::numeric_limits<std::int32_t>::max();
    for (const int resolution : {2, 8, 16}) {
        for (const bool source : {false, true}) {
            Chunk chunk({-1, 0, -1});
            FillWater(chunk, resolution, maximum - 1);
            chunk.water_bed_mm.assign(chunk.water_bed_mm.size(), maximum);
            if (!source) {
                chunk.water_bed_mm.back() = 1;
            }
            const auto before = Snapshot(chunk);
            const auto before_depth = chunk.water_depth_mm;
            const WaterKernels::InteriorInputs inputs{.rain_mm = source ? 2 : 0};
            const auto refused = WaterKernels::StepInterior(chunk, shield, inputs);
            EXPECT_FALSE(refused.applied);
            EXPECT_TRUE(refused.saturated);
            EXPECT_EQ(Snapshot(chunk), before);
            EXPECT_EQ(chunk.water_depth_mm, before_depth);
            const auto accepted = WaterKernels::StepInterior(
                chunk, shield, inputs, WaterKernels::OverflowPolicy::Saturate);
            ASSERT_TRUE(accepted.applied);
            EXPECT_TRUE(accepted.saturated);
            EXPECT_EQ(accepted.depth_before + accepted.source_mm,
                      accepted.depth_after + accepted.sink_mm);
            if (source) {
                EXPECT_EQ(chunk.water_depth_mm,
                          std::vector<std::int32_t>(before_depth.size(), maximum));
            } else {
                EXPECT_GT(accepted.sink_mm, 0);
            }
        }
    }
}

TEST(RegionalWater, CheckedCacheOverflowAndLegacyNormalizationReportSaturation) {
    TerrainGenParams params{};
    params.rivers_enabled = false;
    SHIELD_WorldSystem shield(nullptr, nullptr, params, 1337);
    constexpr auto maximum = std::numeric_limits<std::int32_t>::max();
    Chunk chunk({-1, 0, -1});
    FillWater(chunk, 8, maximum);
    chunk.water_bed_mm.assign(64, maximum);
    chunk.water_src_mm.assign(64, 24);
    const WaterKernels::InteriorInputs inputs{.finite_hydrology = false};
    const auto refused = WaterKernels::StepInterior(chunk, shield, inputs);
    EXPECT_FALSE(refused.applied);
    EXPECT_TRUE(refused.saturated);
    EXPECT_EQ(chunk.water_src_mm, std::vector<std::int32_t>(64, 24));
    EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(64, maximum));
    const auto accepted =
        WaterKernels::StepInterior(chunk, shield, inputs, WaterKernels::OverflowPolicy::Saturate);
    ASSERT_TRUE(accepted.applied);
    EXPECT_TRUE(accepted.saturated);
    EXPECT_EQ(accepted.source_mm, 0);
    Chunk cold({-1, 0, -1}), legacy_cold({-1, 0, -1});
    FillWater(cold, 8);
    FillWater(legacy_cold, 8);
    ASSERT_TRUE(WaterKernels::StepInterior(cold, shield, inputs).applied);
    ASSERT_TRUE(WaterKernels::StepInterior(
                    legacy_cold, shield, inputs, WaterKernels::OverflowPolicy::Saturate)
                    .applied);
    EXPECT_EQ(cold.water_src_mm, legacy_cold.water_src_mm);
    EXPECT_EQ(cold.water_src_mm, std::vector<std::int32_t>(64, 0));
    EXPECT_EQ(cold.water_depth_mm, legacy_cold.water_depth_mm);
    for (const auto bed : {std::numeric_limits<std::int32_t>::min(), -maximum}) {
        SCOPED_TRACE(bed);
        chunk.water_bed_mm.assign(64, bed);
        const auto before = Snapshot(chunk);
        const auto sea = WaterKernels::StepInterior(chunk, shield, {});
        EXPECT_EQ(sea.applied, bed == -maximum);
        EXPECT_EQ(sea.saturated, bed != -maximum);
        if (sea.applied) {
            // An applied step may refresh derived surface levels, but not depth.
            EXPECT_EQ(chunk.water_depth_mm, std::get<0>(before));
        } else {
            EXPECT_EQ(Snapshot(chunk), before);
        }
        const auto legacy =
            WaterKernels::StepInterior(chunk, shield, {}, WaterKernels::OverflowPolicy::Saturate);
        EXPECT_TRUE(legacy.applied);
        EXPECT_EQ(legacy.saturated, bed != -maximum);
        EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(64, maximum));
    }
    FillWater(chunk, 8, std::numeric_limits<std::int32_t>::min());
    const auto normalized =
        WaterKernels::StepInterior(chunk, shield, {}, WaterKernels::OverflowPolicy::Saturate);
    ASSERT_TRUE(normalized.applied);
    EXPECT_TRUE(normalized.saturated);
    EXPECT_EQ(normalized.depth_before + normalized.source_mm,
              normalized.depth_after + normalized.sink_mm);
    EXPECT_EQ(Mass(chunk), 0);
}

TEST(RegionalWater, ExtremeMomentumAndUncachedSourcesRefuseWithoutPublishing) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    constexpr auto maximum = std::numeric_limits<std::int32_t>::max();
    Chunk chunk({-1, 0, -1});
    FillWater(chunk, 32, maximum);
    chunk.water_bed_mm.assign(1024, std::numeric_limits<std::int32_t>::min());
    chunk.water_bed_mm[0] = maximum;
    chunk.water_edge_flux.assign(2048, maximum);
    const auto before = Snapshot(chunk);
    const auto refused = WaterKernels::StepInterior(chunk, shield, {});
    EXPECT_FALSE(refused.applied);
    EXPECT_TRUE(refused.saturated);
    EXPECT_EQ(Snapshot(chunk), before);
    const auto accepted =
        WaterKernels::StepInterior(chunk, shield, {}, WaterKernels::OverflowPolicy::Saturate);
    ASSERT_TRUE(accepted.applied);
    EXPECT_TRUE(accepted.saturated);
    EXPECT_EQ(accepted.depth_before + accepted.source_mm, accepted.depth_after + accepted.sink_mm);
    for (const auto flux : chunk.water_edge_flux) {
        EXPECT_GE(flux, -2000000000);
        EXPECT_LE(flux, 2000000000);
    }
    FillWater(chunk, 8, maximum);
    const auto uncached = Snapshot(chunk);
    const auto source_refusal =
        WaterKernels::StepInterior(chunk, shield, {.finite_hydrology = false, .rain_mm = 1});
    EXPECT_FALSE(source_refusal.applied);
    EXPECT_TRUE(source_refusal.saturated);
    EXPECT_EQ(Snapshot(chunk), uncached);
}

TEST(RegionalWater, SeamReceiverCapacityRefusesOrSaturatesInBothDirectionsAndAxes) {
    constexpr auto maximum = std::numeric_limits<std::int32_t>::max();
    for (const int resolution : {2, 8, 16, 32}) {
        for (const bool is_x : {false, true}) {
            for (const bool reverse : {false, true}) {
                for (const int room : {0, 1}) {
                    Chunk owner({-1, 0, -1}), neighbor(is_x ? IVec3(0, 0, -1) : IVec3(-1, 0, 0));
                    FillWater(owner, resolution, reverse ? maximum - room : maximum);
                    FillWater(neighbor, resolution, reverse ? maximum : maximum - room);
                    owner.water_bed_mm.assign(owner.water_bed_mm.size(), reverse ? 1 : maximum);
                    neighbor.water_bed_mm.assign(neighbor.water_bed_mm.size(),
                                                 reverse ? maximum : 1);
                    const auto before_a = owner.water_depth_mm, before_b = neighbor.water_depth_mm;
                    const auto before = Mass(owner) + Mass(neighbor);
                    const auto state_a = Snapshot(owner), state_b = Snapshot(neighbor);
                    const auto refused = WaterKernels::StepSharedFace(owner, neighbor, is_x);
                    EXPECT_FALSE(refused.applied);
                    EXPECT_TRUE(refused.saturated);
                    EXPECT_EQ(Snapshot(owner), state_a);
                    EXPECT_EQ(Snapshot(neighbor), state_b);
                    EXPECT_EQ(owner.water_depth_mm, before_a);
                    EXPECT_EQ(neighbor.water_depth_mm, before_b);
                    EXPECT_EQ(owner.water_edge_flux,
                              std::vector<std::int32_t>(2 * before_a.size(), 0));
                    const auto accepted = WaterKernels::StepSharedFace(
                        owner, neighbor, is_x, WaterKernels::OverflowPolicy::Saturate);
                    ASSERT_TRUE(accepted.applied);
                    EXPECT_TRUE(accepted.saturated);
                    EXPECT_EQ(Mass(owner) + Mass(neighbor), before);
                    for (int t = 0; t < resolution; ++t) {
                        const auto ai =
                            static_cast<std::size_t>(is_x ? t * resolution + resolution - 1
                                                          : (resolution - 1) * resolution + t);
                        const auto bi = static_cast<std::size_t>(is_x ? t * resolution : t);
                        EXPECT_EQ(owner.water_depth_mm[ai], reverse ? maximum : maximum - room);
                        EXPECT_EQ(neighbor.water_depth_mm[bi], reverse ? maximum - room : maximum);
                        EXPECT_EQ(owner.water_edge_flux[2 * ai + (is_x ? 0u : 1u)],
                                  reverse ? -room : room);
                    }
                }
            }
        }
    }
}

TEST(RegionalWater, MalformedGridsAndFacesRefuseWithoutRepairOrPartialTransfer) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (int fault = 0; fault < 8; ++fault) {
        Chunk owner({-1, 0, -1}), neighbor({0, 0, -1});
        FillWater(owner, 8);
        FillWater(neighbor, 8);
        if (fault == 0) {
            owner.current_water_resolution.store(33);
        } else if (fault == 1) {
            owner.water_bed_mm.pop_back();
        } else if (fault == 2) {
            owner.water_depth_mm.pop_back();
        } else if (fault == 3) {
            owner.water_edge_flux.clear();
        } else if (fault == 4) {
            owner.water_depth_mm.back() = -1;
        } else if (fault == 5) {
            owner.has_water_sim.store(false);
        } else if (fault == 6) {
            neighbor.current_water_resolution.store(4);
        } else {
            neighbor.water_bed_mm.pop_back();
        }
        const auto depths = owner.water_depth_mm, flux = owner.water_edge_flux;
        if (fault < 6) {
            EXPECT_FALSE(WaterKernels::StepInterior(owner, shield, {}).applied);
        }
        EXPECT_FALSE(WaterKernels::StepSharedFace(owner, neighbor, true).applied);
        EXPECT_EQ(owner.water_depth_mm, depths);
        EXPECT_EQ(owner.water_edge_flux, flux);
        EXPECT_EQ(Mass(neighbor), 64000);
    }
    Chunk owner({0, 0, 0}), distant({2, 0, 0});
    FillWater(owner, 8);
    FillWater(distant, 8);
    EXPECT_FALSE(WaterKernels::StepSharedFace(owner, distant, true).applied);
    EXPECT_FALSE(WaterKernels::StepSharedFace(owner, owner, true).applied);
}
} // namespace

namespace {
namespace WaterPersistence = Luminumbra::Persistence;

struct LegacyWaterSave {
    TestSupport::ScopedTempFile directory{"water-migration-", ".world"};
    WorldStreamingState original;
    WaterPersistence::WorldSaveService service;

    const std::filesystem::path& path() const {
        return directory.Path();
    }

    std::shared_ptr<Chunk> add(const IVec3& coords, std::int32_t depth = 1000) {
        auto chunk = original.get_or_create_chunk(coords);
        FillWater(*chunk, 4, depth);
        chunk->water_flow_data.assign(16, Vec2(0.25f, -0.5f));
        chunk->water_sim_terrain_height.assign(16, 1.0f);
        chunk->is_water_sleeping.store(true);
        chunk->ticks_below_threshold = 120;
        chunk->max_water_delta_last_tick = 0.125f;
        chunk->set_state(ChunkState::Idle);
        return chunk;
    }

    bool write(std::vector<std::string>& errors, bool indexed = false) const {
        if (!indexed) {
            return service.save_world(original, path(), &errors);
        }
        WaterPersistence::SaveTransaction transaction(
            path(), 0, {}, &WaterPersistence::WorldSaveService::member_digest);
        return transaction.begin(&errors) && service.save_world(original, path(), &errors) &&
               WaterPersistence::WorldSaveService::finalize_indexed_envelope(path(), &errors) &&
               transaction.commit(&errors);
    }

    // Saves the dirty chunks of `loaded` back into this world as one indexed commit.
    bool save_dirty(WorldStreamingState& loaded, std::vector<std::string>& errors) const {
        WaterPersistence::SaveTransaction transaction(
            path(), 0, {}, &WaterPersistence::WorldSaveService::member_digest);
        return transaction.begin(&errors) &&
               service.save_dirty_chunks(loaded, path(), &errors).saved &&
               WaterPersistence::WorldSaveService::finalize_indexed_envelope(path(), &errors) &&
               transaction.commit(&errors);
    }

    auto bytes() const {
        std::map<std::filesystem::path, std::string> result;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path())) {
            if (entry.is_regular_file()) {
                const WaterPersistence::SavedInputFile input(entry.path());
                std::string payload;
                // Fixture members are small; verify type, length and bytes on one handle.
                EXPECT_TRUE(input.read(payload, std::size_t{16} * 1024 * 1024));
                result.emplace(entry.path().lexically_relative(path()), std::move(payload));
            }
        }
        return result;
    }
};

void VerifyColdWaterMigration(bool indexed) {
    SCOPED_TRACE(indexed);
    LegacyWaterSave saved;
    const auto first = saved.add({-40, 2, 70});
    first->set_water_authority();
    const auto second = saved.add({50, -3, -80}, 2000);
    const auto duplicate = saved.add({-40, -2, 70});
    duplicate->sdf_data.assign(17u * 17u * 17u, -2.0f);
    duplicate->mark_sdf_loaded_or_edited();
    const auto terrain = saved.original.get_or_create_chunk({-40, 0, 70});
    terrain->sdf_data.assign(17u * 17u * 17u, -3.0f);
    terrain->mark_sdf_loaded_or_edited();
    std::vector<std::string> errors;
    ASSERT_TRUE(saved.write(errors, indexed));
    const auto bytes = saved.bytes();
    WorldStreamingState migrated;
    std::vector<IVec3> inventory;
    const std::unordered_set<ChunkID> retain_none;
    ASSERT_TRUE(saved.service.load_world(
        migrated, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
    ASSERT_TRUE(errors.empty());
    EXPECT_EQ(saved.bytes(), bytes);
    for (const auto& source : {first, second}) {
        auto coords = source->get_coords();
        coords.y = 0;
        const auto owner = migrated.find_chunk(coords);
        ASSERT_NE(owner, nullptr);
        EXPECT_TRUE(owner->has_water_authority());
        EXPECT_TRUE(owner->same_water_state(*source));
        EXPECT_TRUE(owner->is_voxel_data_dirty());
    }
    const auto migrated_terrain = migrated.find_chunk(terrain->get_id());
    ASSERT_NE(migrated_terrain, nullptr);
    EXPECT_EQ(migrated_terrain->sdf_data, terrain->sdf_data);
    EXPECT_TRUE(migrated_terrain->has_terrain_authority());
    std::size_t owners = 0;
    for (const auto& chunk : migrated.snapshot_chunks()) {
        owners += chunk->has_water_authority() ? 1u : 0u;
        if (chunk->get_coords().y != 0) {
            EXPECT_FALSE(chunk->has_water_sim.load());
            EXPECT_TRUE(chunk->water_depth_mm.empty());
            EXPECT_TRUE(chunk->is_voxel_data_dirty());
            EXPECT_EQ(chunk->has_terrain_authority(), chunk->get_id() == duplicate->get_id());
        }
    }
    EXPECT_EQ(owners, 2u);
    const auto retired_terrain = migrated.find_chunk(duplicate->get_id());
    ASSERT_NE(retired_terrain, nullptr);
    EXPECT_EQ(retired_terrain->sdf_data, duplicate->sdf_data);
    EXPECT_TRUE(duplicate->same_water_state(*first));
    const auto staged_chunks = migrated.snapshot_chunks();
    for (const auto& source : {first, second}) {
        int rx = 0, rz = 0;
        WaterPersistence::WorldSaveService::region_coords_for_chunk(source->get_coords(), rx, rz);
        EXPECT_EQ(saved.service.region_simulation_digest(saved.path(), {rx, rz}, staged_chunks),
                  saved.service.region_simulation_digest({}, {rx, rz}, staged_chunks));
    }

    // An aborted compound save restores every payload; dirty staging can retry.
    {
        WaterPersistence::SaveTransaction transaction(
            saved.path(), 0, {}, &WaterPersistence::WorldSaveService::member_digest);
        ASSERT_TRUE(transaction.begin(&errors));
        ASSERT_TRUE(saved.service.save_dirty_chunks(migrated, saved.path(), &errors).saved);
        EXPECT_FALSE(WaterPersistence::WorldSaveService::write_member_bytes(
            saved.path(), "invalid-member", "refuse", &errors));
    }
    EXPECT_EQ(saved.bytes(), bytes);
    for (const auto& chunk : migrated.snapshot_chunks()) {
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
    }
    errors.clear();
    {
        WaterPersistence::SaveTransaction transaction(
            saved.path(), 0, {}, &WaterPersistence::WorldSaveService::member_digest);
        ASSERT_TRUE(transaction.begin(&errors));
        ASSERT_TRUE(saved.service.save_dirty_chunks(migrated, saved.path(), &errors).saved);
        ASSERT_TRUE(
            WaterPersistence::WorldSaveService::finalize_indexed_envelope(saved.path(), &errors));
        ASSERT_TRUE(transaction.commit(&errors));
    }
    WorldStreamingState reopened;
    ASSERT_TRUE(saved.service.load_world(
        reopened, saved.path(), errors, {}, nullptr, &inventory, nullptr, true));
    EXPECT_EQ(WaterPersistence::ComputeWorldStreamingStateHash(reopened),
              WaterPersistence::ComputeWorldStreamingStateHash(migrated));
    const auto retired_first = reopened.find_chunk(first->get_id());
    const auto retired_duplicate = reopened.find_chunk(duplicate->get_id());
    ASSERT_NE(retired_first, nullptr);
    ASSERT_NE(retired_duplicate, nullptr);
    EXPECT_FALSE(retired_first->has_water_sim.load());
    EXPECT_FALSE(retired_duplicate->has_water_sim.load());
    EXPECT_TRUE(first->has_water_sim.load());
    EXPECT_EQ(saved.original.size(), 4u);
    const WaterPersistence::WorldSaveService::AuthorityReadLimits limits{
        .members = 64,
        .records = 128,
        .headers = 256,
        .probes = 256,
        .compressed_member_bytes = 4u * 1024u * 1024u,
        .compressed_total_bytes = 16u * 1024u * 1024u,
        .decoded_member_bytes = 4u * 1024u * 1024u,
        .decoded_total_bytes = 16u * 1024u * 1024u,
        .control_bytes = 128u * 1024u};
    WaterPersistence::WorldSaveService::AuthorityWindowReader reader;
    std::string admission_error;
    ASSERT_TRUE(reader.admit(saved.path(), limits, admission_error)) << admission_error;
    for (const auto& source : {first, second}) {
        const auto coords = source->get_coords();
        const auto window = reader.read({coords.x, coords.x, coords.z, coords.z}, limits);
        EXPECT_EQ(window.membership,
                  WaterPersistence::WorldSaveService::AuthorityMembership::Present)
            << window.error;
    }
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    // Regional scheduling defers resizing to funded preparation, so the restored
    // owner keeps its saved grid exactly.
    water.SetRegionalScheduling(true);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    shield.remember_durable_chunks(inventory);
    shield.set_durable_chunk_loader(
        [&](const IVec3& coords) {
            return WaterPersistence::WorldSaveService::read_chunk(saved.path(), coords).chunk;
        },
        [](const std::string&) { ADD_FAILURE() << "Migrated water owner must restore"; });
    const auto restored = shield.resolve_water_column({50, 0, -80});
    ASSERT_NE(restored, nullptr);
    EXPECT_TRUE(restored->same_water_state(*second));
    EXPECT_FALSE(shield.durable_read_failed());
}

TEST(RegionalWaterMigration, AllColdRecordsAndEqualDuplicatesBecomeCanonicalOwners) {
    VerifyColdWaterMigration(false);
    VerifyColdWaterMigration(true);
}

TEST(RegionalWaterMigration, ConflictingLayersKeepSurfaceBytesAcrossFormatsAndRetention) {
    for (const bool indexed : {false, true}) {
        for (const bool cold : {false, true}) {
            for (const bool reverse : {false, true}) {
                SCOPED_TRACE(::testing::Message() << indexed << ',' << cold << ',' << reverse);
                LegacyWaterSave saved;
                for (const int y : (reverse ? std::array{3, 0, -2} : std::array{-2, 0, 3})) {
                    saved.add({-40, y, 70}, 1000 + y);
                }
                const auto surface = saved.original.find_chunk({-40, 0, 70});
                surface->water_bed_mm[0] = -123;
                surface->water_edge_flux[0] = -321;
                surface->water_level_data[0] = 0.875f;
                surface->water_flow_data[0] = Vec2(-0.75f, 0.5f);
                surface->water_sim_terrain_height[0] = -0.125f;
                surface->is_water_sleeping.store(false);
                surface->ticks_below_threshold = 7;
                surface->max_water_delta_last_tick = 0.25f;
                std::vector<std::string> errors;
                ASSERT_TRUE(saved.write(errors, indexed));
                const auto bytes = saved.bytes();
                WorldStreamingState loaded;
                const std::unordered_set<ChunkID> retain_none;
                ASSERT_TRUE(saved.service.load_world(loaded,
                                                     saved.path(),
                                                     errors,
                                                     {},
                                                     cold ? &retain_none : nullptr,
                                                     nullptr,
                                                     nullptr,
                                                     true));
                ASSERT_TRUE(errors.empty());
                const auto owner = loaded.find_chunk(surface->get_id());
                ASSERT_NE(owner, nullptr);
                EXPECT_TRUE(owner->has_water_authority());
                EXPECT_TRUE(owner->same_water_state(*surface));
                for (const int y : {-2, 3}) {
                    const auto retired = loaded.find_chunk({-40, y, 70});
                    ASSERT_NE(retired, nullptr);
                    EXPECT_TRUE(retired->has_pending_water_retirement());
                    EXPECT_TRUE(retired->water_depth_mm.empty());
                    EXPECT_FALSE(retired->has_water_authority());
                }
                EXPECT_EQ(saved.bytes(), bytes);
                ASSERT_TRUE(saved.save_dirty(loaded, errors));
                WorldStreamingState reopened;
                ASSERT_TRUE(saved.service.load_world(
                    reopened, saved.path(), errors, {}, nullptr, nullptr, nullptr, true));
                EXPECT_EQ(saved.service.world_hash(reopened), saved.service.world_hash(loaded));
            }
        }
    }
}

TEST(RegionalWaterMigration, EnabledFrameWaterSaveReopensWithProductionRegionalProfile) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    world::GameSession legacy(world::GameSession::AuthorityProfileOptions{},
                              world::GameSession::AuthorityProfileTestOnly{});
    world::GameSession production;
    for (auto* session : {&legacy, &production}) {
        session->SetJobSystem(&jobs);
        session->SetRootPath(root.root_string());
        session->SetActiveRegionsEnabled(true);
        session->SetWeatherRainEnabled(false);
        ASSERT_TRUE(session->CreateWorld("Water migration", "1337", "default"));
        session->SetReplicatedSimulationAnchors({});
    }
    LegacyWaterSave saved;
    for (const int y : {-2, 0, 3}) {
        const auto chunk = saved.add({0, y, 0}, 1000 + y);
        ASSERT_TRUE(legacy.GetWorldSystem()->adopt_streamed_chunk(chunk));
    }
    const auto surface = saved.original.find_chunk({0, 0, 0});
    ASSERT_TRUE(legacy.SaveWorldStateTo(saved.path()));
    const auto bytes = saved.bytes();
    ASSERT_TRUE(production.LoadWorldStateFrom(saved.path())) << production.GetWorldOpenError();
    EXPECT_TRUE(production.ActiveRegionsEnabled());
    const auto owner = production.GetWorldSystem()->resolve_water_column({0, 0, 0});
    ASSERT_NE(owner, nullptr);
    EXPECT_TRUE(owner->has_water_authority());
    EXPECT_TRUE(owner->same_water_state(*surface));
    EXPECT_EQ(saved.bytes(), bytes);
}

namespace {
// A cancelled regional load must leave the staging state, inventory and saved bytes untouched.
void ExpectCancelledLoadLeavesNothing(const LegacyWaterSave& saved,
                                      const std::unordered_set<ChunkID>* retain,
                                      std::vector<IVec3>* inventory_out) {
    const auto bytes = saved.bytes();
    WorldStreamingState loaded;
    std::vector<std::string> errors;
    std::stop_source cancelled;
    cancelled.request_stop();
    EXPECT_FALSE(saved.service.load_world(
        loaded, saved.path(), errors, cancelled.get_token(), retain, inventory_out, nullptr, true));
    EXPECT_TRUE(loaded.empty());
    if (inventory_out) {
        EXPECT_TRUE(inventory_out->empty());
    }
    ASSERT_FALSE(errors.empty());
    EXPECT_EQ(errors.back(), "Saved-world validation cancelled.");
    EXPECT_EQ(saved.bytes(), bytes);
}

void ExpectRegionalShieldResolvesOwner(const std::shared_ptr<Chunk>& owner,
                                       const IVec3& coords,
                                       const Chunk& source) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    water.SetRegionalScheduling(true);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    owner->set_state(ChunkState::Idle);
    ASSERT_TRUE(shield.adopt_streamed_chunk(owner));
    EXPECT_EQ(shield.resolve_water_column(coords), owner);
    EXPECT_TRUE(owner->same_water_state(source));
}

void VerifyIndexedUnownedCanonicalWater(int scenario) {
    const bool terrain_owned = (scenario & 1) != 0;
    const bool cold = (scenario & 2) != 0;
    const bool collect_inventory = (scenario & 4) != 0;
    SCOPED_TRACE(terrain_owned);
    SCOPED_TRACE(cold);
    SCOPED_TRACE(collect_inventory);
    LegacyWaterSave saved;
    const IVec3 coords(-40, 0, 70);
    const auto source = saved.add(coords, 2345);
    if (terrain_owned) {
        source->sdf_data.assign(17u * 17u * 17u, -3.0f);
        source->mark_sdf_loaded_or_edited();
    }
    ASSERT_FALSE(source->has_water_authority());
    std::vector<std::string> errors;
    ASSERT_TRUE(saved.write(errors, true));
    const auto bytes = saved.bytes();
    // Indexed admission alone must not manufacture ownership. Regional
    // loading has to claim this sole record, including when it is cold.
    const auto exact = WaterPersistence::WorldSaveService::read_chunk(saved.path(), coords);
    ASSERT_NE(exact.chunk, nullptr);
    EXPECT_FALSE(exact.chunk->has_water_authority());
    WorldStreamingState loaded;
    std::vector<IVec3> inventory;
    const std::unordered_set<ChunkID> retain_none;
    auto* inventory_out = collect_inventory ? &inventory : nullptr;
    const auto* retain = cold ? &retain_none : nullptr;
    ExpectCancelledLoadLeavesNothing(saved, retain, inventory_out);
    ASSERT_TRUE(saved.service.load_world(
        loaded, saved.path(), errors, {}, retain, inventory_out, nullptr, true));
    ASSERT_TRUE(errors.empty());
    const auto owner = loaded.find_chunk(coords);
    ASSERT_NE(owner, nullptr);
    EXPECT_TRUE(owner->has_water_authority());
    EXPECT_TRUE(owner->same_water_state(*source));
    EXPECT_EQ(owner->has_terrain_authority(), terrain_owned);
    EXPECT_EQ(owner->sdf_data, source->sdf_data);
    EXPECT_TRUE(owner->is_voxel_data_dirty());
    if (collect_inventory) {
        EXPECT_EQ(inventory, (std::vector<IVec3>{coords}));
    }
    EXPECT_EQ(saved.bytes(), bytes);
    ExpectRegionalShieldResolvesOwner(owner, coords, *source);
    ASSERT_TRUE(saved.save_dirty(loaded, errors));
    const auto reopened = WaterPersistence::WorldSaveService::read_chunk(saved.path(), coords);
    ASSERT_NE(reopened.chunk, nullptr);
    EXPECT_TRUE(reopened.chunk->has_water_authority());
    EXPECT_TRUE(reopened.chunk->same_water_state(*source));
}

// The migrated source keeps its terrain and an off-layer duplicate retires its water.
void ExpectDormantSourcesRetired(const WorldStreamingState& loaded,
                                 const Chunk& source,
                                 int duplicate_y) {
    const auto retired = loaded.find_chunk(source.get_id());
    ASSERT_NE(retired, nullptr);
    EXPECT_FALSE(retired->has_water_authority());
    EXPECT_TRUE(retired->has_pending_water_retirement());
    EXPECT_TRUE(retired->has_terrain_authority());
    EXPECT_EQ(retired->sdf_data, source.sdf_data);
    if (duplicate_y == 2) {
        const auto duplicate = loaded.find_chunk({0, 2, 0});
        ASSERT_NE(duplicate, nullptr);
        EXPECT_FALSE(duplicate->has_water_authority());
        EXPECT_TRUE(duplicate->has_pending_water_retirement());
    }
}

void VerifyDormantOffLayerMigration(int scenario) {
    constexpr std::array duplicate_layers{-1, 0, 2};
    const bool indexed = scenario % 2 != 0;
    // Uninitialized at Off/default resolution, or initialized but Off.
    const int dormant_state = (scenario / 2) % 3;
    const int duplicate_y = duplicate_layers[static_cast<std::size_t>(scenario / 6)];
    SCOPED_TRACE(indexed);
    SCOPED_TRACE(dormant_state);
    SCOPED_TRACE(duplicate_y);
    LegacyWaterSave saved;
    const auto add_dormant = [&](int y) {
        auto chunk = saved.add({0, y, 0});
        chunk->clear_water_data();
        chunk->current_water_resolution.store(dormant_state == 1 ? 8 : 0);
        chunk->has_water_sim.store(dormant_state == 2);
        chunk->is_water_sleeping.store(true);
        chunk->ticks_below_threshold = 120;
        chunk->max_water_delta_last_tick = 0.125f;
        chunk->set_water_authority();
        return chunk;
    };
    const auto source = add_dormant(-2);
    source->sdf_data.assign(17u * 17u * 17u, -2.0f);
    source->mark_sdf_loaded_or_edited();
    if (duplicate_y != -1) {
        add_dormant(duplicate_y);
    }
    std::vector<std::string> errors;
    ASSERT_TRUE(saved.write(errors, indexed));
    const auto bytes = saved.bytes();
    WorldStreamingState loaded;
    const std::unordered_set<ChunkID> retain_none;
    ASSERT_TRUE(saved.service.load_world(
        loaded, saved.path(), errors, {}, &retain_none, nullptr, nullptr, true));
    ASSERT_TRUE(errors.empty());
    const auto owner = loaded.find_chunk({0, 0, 0});
    ASSERT_NE(owner, nullptr);
    EXPECT_TRUE(owner->has_water_authority());
    EXPECT_EQ(owner->has_water_sim.load(), dormant_state == 2);
    EXPECT_TRUE(owner->same_water_state(*source));
    EXPECT_TRUE(owner->is_voxel_data_dirty());
    ExpectDormantSourcesRetired(loaded, *source, duplicate_y);
    EXPECT_EQ(saved.bytes(), bytes);
    ASSERT_TRUE(saved.save_dirty(loaded, errors));
    WorldStreamingState reopened;
    ASSERT_TRUE(saved.service.load_world(
        reopened, saved.path(), errors, {}, nullptr, nullptr, nullptr, true));
    const auto restored = reopened.find_chunk({0, 0, 0});
    ASSERT_NE(restored, nullptr);
    EXPECT_TRUE(restored->has_water_authority());
    EXPECT_TRUE(restored->same_water_state(*source));
    EXPECT_EQ(WaterPersistence::ComputeWorldStreamingStateHash(reopened),
              WaterPersistence::ComputeWorldStreamingStateHash(loaded));
}
} // namespace

TEST(RegionalWaterMigration, IndexedUnownedCanonicalWaterSurvivesLoadAndResolution) {
    // All eight combinations of terrain ownership, retention and inventory collection.
    for (int scenario = 0; scenario < 8; ++scenario) {
        VerifyIndexedUnownedCanonicalWater(scenario);
    }
}

TEST(RegionalWaterMigration, DormantOffLayerOwnersMigrateWithoutActiveGrids) {
    // Two formats, three dormant states and three duplicate destinations: 18 cases.
    for (int scenario = 0; scenario < 18; ++scenario) {
        VerifyDormantOffLayerMigration(scenario);
    }
}

TEST(RegionalWaterMigration, TerrainLessDormantOwnersReloadAfterSaveAndEviction) {
    for (const bool threaded : {false, true}) {
        for (int dormant = 0; dormant < 3; ++dormant) {
            SCOPED_TRACE(threaded);
            SCOPED_TRACE(dormant);
            LegacyWaterSave saved;
            const auto source = saved.add({0, 2, 0});
            source->clear_water_data();
            source->current_water_resolution.store(dormant == 1 ? 8 : 0);
            source->has_water_sim.store(dormant == 2);
            source->set_water_authority();
            std::vector<std::string> errors;
            ASSERT_TRUE(saved.write(errors));
            WorldStreamingState loaded;
            std::vector<IVec3> inventory;
            ASSERT_TRUE(saved.service.load_world(
                loaded, saved.path(), errors, {}, nullptr, &inventory, nullptr, true));
            const auto owner = loaded.find_chunk({0, 0, 0});
            ASSERT_NE(owner, nullptr);
            ASSERT_TRUE(owner->sdf_data.empty());
            ASSERT_TRUE(owner->heightmap_data.empty());
            ASSERT_TRUE(saved.save_dirty(loaded, errors));
            // Match the save boundary: newly committed owners join the durable
            // inventory, which still describes the pre-migration records above.
            inventory.push_back(owner->get_coords());

            JobSystem jobs;
            if (threaded)
                jobs.startup(1);
            SHIELD_WorldSystem shield(
                threaded ? &jobs : nullptr, nullptr, TerrainGenParams{}, 1337);
            WaterSystem water(nullptr, &shield);
            water.SetRegionalScheduling(true);
            shield.SetWaterSystem(&water);
            shield.set_durable_residency(true);
            shield.remember_durable_chunks(inventory);
            int reads = 0;
            shield.set_durable_chunk_loader(
                [&](const IVec3& coords) {
                    ++reads;
                    return WaterPersistence::WorldSaveService::read_chunk(saved.path(), coords)
                        .chunk;
                },
                [](const std::string& error) { ADD_FAILURE() << error; });
            const auto admitted = shield.resolve_water_column({0, 0, 0});
            ASSERT_NE(admitted, nullptr);
            EXPECT_EQ(reads, 1);
            EXPECT_TRUE(admitted->same_water_state(*source));
            EXPECT_EQ(shield.water_columns_generated(), 0u);
            ASSERT_EQ(shield.parking_status().parked_count, 1u);
            shield.release_clean_parked_chunks();
            EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
            EXPECT_EQ(shield.parking_status().parked_count, 0u);
            const auto restored = shield.resolve_water_column({0, 0, 0});
            ASSERT_NE(restored, nullptr);
            EXPECT_NE(restored, admitted);
            EXPECT_EQ(reads, 2);
            EXPECT_TRUE(restored->same_water_state(*source));
            EXPECT_EQ(shield.water_columns_generated(), 0u);
            EXPECT_FALSE(shield.durable_read_failed());
            shield.dispatch_generation_jobs(std::vector<IVec3>{{2, 0, 0}});
            shield.wait_for_admitted_streaming_jobs();
            const auto generated = shield.find_streamed_chunk({2, 0, 0});
            ASSERT_NE(generated, nullptr);
            EXPECT_EQ(generated->get_state(), ChunkState::Idle);
            EXPECT_EQ(generated->sdf_data.size(), 17u * 17u * 17u);
            EXPECT_FALSE(shield.durable_read_failed());
        }
    }
}

TEST(RegionalWaterMigration, RetainedOffArraysMigrateAndRoundTripUnchanged) {
    for (const bool indexed : {false, true}) {
        for (const int y : {0, 2}) {
            for (const int resolution : {4, 8, 16, 32}) {
                SCOPED_TRACE(indexed);
                SCOPED_TRACE(y);
                SCOPED_TRACE(resolution);
                LegacyWaterSave saved;
                const auto source = saved.add({0, y, 0});
                FillWater(*source, resolution);
                for (std::size_t cell = 0; cell < source->water_depth_mm.size(); ++cell) {
                    source->water_depth_mm[cell] = static_cast<std::int32_t>(cell);
                    source->water_bed_mm[cell] = -static_cast<std::int32_t>(cell);
                    source->water_edge_flux[2u * cell] = static_cast<std::int32_t>(cell + 1u);
                    source->water_edge_flux[2u * cell + 1u] = -static_cast<std::int32_t>(cell + 2u);
                }
                WaterSystem water(nullptr, nullptr);
                ASSERT_TRUE(water.ResizeSimulationGrid(*source, WaterDetailLevel::Off));
                ASSERT_FALSE(source->has_water_sim.load());
                ASSERT_EQ(source->current_water_resolution.load(), 0);
                const auto depths = source->water_depth_mm;
                const auto beds = source->water_bed_mm;
                const auto flux = source->water_edge_flux;
                std::vector<std::string> errors;
                ASSERT_TRUE(saved.write(errors, indexed));
                const auto bytes = saved.bytes();
                WorldStreamingState loaded;
                const std::unordered_set<ChunkID> retain_none;
                ASSERT_TRUE(saved.service.load_world(
                    loaded, saved.path(), errors, {}, &retain_none, nullptr, nullptr, true));
                ASSERT_TRUE(errors.empty());
                EXPECT_EQ(saved.bytes(), bytes);
                const auto owner = loaded.find_chunk({0, 0, 0});
                ASSERT_NE(owner, nullptr);
                EXPECT_TRUE(owner->has_water_authority());
                EXPECT_TRUE(owner->same_water_state(*source));
                EXPECT_EQ(owner->water_depth_mm, depths);
                EXPECT_EQ(owner->water_bed_mm, beds);
                EXPECT_EQ(owner->water_edge_flux, flux);
                ASSERT_TRUE(saved.save_dirty(loaded, errors));
                const auto reopened =
                    WaterPersistence::WorldSaveService::read_chunk(saved.path(), {0, 0, 0});
                ASSERT_NE(reopened.chunk, nullptr);
                EXPECT_TRUE(reopened.chunk->same_water_state(*source));
                EXPECT_EQ(reopened.chunk->water_depth_mm, depths);
                EXPECT_EQ(reopened.chunk->water_bed_mm, beds);
                EXPECT_EQ(reopened.chunk->water_edge_flux, flux);
            }
        }
    }
}

TEST(RegionalWaterMigration, RetainedOffPartialGridsRefuseWithoutChangingSavedBytes) {
    for (int fault = 0; fault < 7; ++fault) {
        SCOPED_TRACE(fault);
        LegacyWaterSave saved;
        const auto source = saved.add({0, 2, 0});
        WaterSystem water(nullptr, nullptr);
        ASSERT_TRUE(water.ResizeSimulationGrid(*source, WaterDetailLevel::Off));
        if (fault == 0) {
            source->water_bed_mm.pop_back();
        } else if (fault == 1) {
            source->water_edge_flux.pop_back();
        } else if (fault == 2) {
            source->water_depth_mm.resize(9);
            source->water_bed_mm.resize(9);
            source->water_edge_flux.resize(18);
        } else if (fault == 3) {
            source->current_water_resolution.store(8);
        } else if (fault == 4) {
            source->water_level_data = {1.0f};
        } else if (fault == 5) {
            source->water_sim_terrain_height = {1.0f};
        } else {
            source->water_flow_data = {Vec2(0.0f)};
        }
        std::vector<std::string> errors;
        ASSERT_TRUE(saved.write(errors));
        const auto bytes = saved.bytes();
        WorldStreamingState loaded;
        std::vector<IVec3> inventory;
        EXPECT_FALSE(saved.service.load_world(
            loaded, saved.path(), errors, {}, nullptr, &inventory, nullptr, true));
        EXPECT_FALSE(errors.empty());
        EXPECT_TRUE(loaded.empty());
        EXPECT_TRUE(inventory.empty());
        EXPECT_EQ(saved.bytes(), bytes);
    }
}

TEST(RegionalWaterMigration, TerrainLessReadValidatesDormantShapesAndFiniteValues) {
    for (int fault = 0; fault < 12; ++fault) {
        SCOPED_TRACE(fault);
        SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        const IVec3 coords(0, 0, 0);
        auto chunk = std::make_shared<Chunk>(coords);
        FillWater(*chunk, 4);
        chunk->has_water_sim.store(false);
        chunk->water_sim_terrain_height.assign(16, 1.0f);
        chunk->water_flow_data.assign(16, Vec2(0.0f));
        chunk->set_water_authority();
        const float nonfinite = std::numeric_limits<float>::infinity();
        if (fault == 1) {
            chunk->water_level_data[0] = nonfinite;
        } else if (fault == 2) {
            chunk->water_sim_terrain_height[0] = nonfinite;
        } else if (fault == 3) {
            chunk->water_flow_data[0].x = nonfinite;
        } else if (fault == 4) {
            chunk->water_rest_level.assign(16, nonfinite);
        } else if (fault == 5) {
            chunk->water_rest_level = {0.0f};
        } else if (fault == 6) {
            chunk->water_depth_mm[0] = -1;
        } else if (fault == 7) {
            chunk->current_water_resolution.store(3);
        } else if (fault == 8) {
            chunk->water_edge_flux.clear();
        } else if (fault == 9) {
            chunk->water_bed_mm.clear();
        } else if (fault == 10) {
            chunk->water_flow_data.resize(1025);
        } else if (fault == 11) {
            chunk->has_water_sim.store(true);
            chunk->water_flow_data.clear();
        }
        const auto depths = chunk->water_depth_mm;
        const auto beds = chunk->water_bed_mm;
        const auto flux = chunk->water_edge_flux;
        shield.remember_durable_chunks({coords});
        shield.set_durable_chunk_loader([&](const IVec3&) { return chunk; }, {});
        const auto read = shield.inspect_water_column(coords);
        EXPECT_EQ(read, fault == 0 ? chunk : nullptr);
        EXPECT_EQ(shield.durable_read_failed(), fault != 0);
        EXPECT_EQ(chunk->water_depth_mm, depths);
        EXPECT_EQ(chunk->water_bed_mm, beds);
        EXPECT_EQ(chunk->water_edge_flux, flux);
        EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
    }
}

TEST(RegionalWaterMigration, UnownedCanonicalAndDormantOffLayerPartialStatesRefuse) {
    for (const bool indexed : {false, true}) {
        for (const int y : {0, 2}) {
            // Unowned Y=0 cases have payloads; empty dormant stamps belong to owners.
            for (int fault = 0; fault < (y == 0 ? 3 : 5); ++fault) {
                SCOPED_TRACE(indexed);
                SCOPED_TRACE(y);
                SCOPED_TRACE(fault);
                LegacyWaterSave saved;
                const auto source = saved.add({0, y, 0});
                if (y != 0) {
                    source->set_water_authority();
                }
                if (fault == 0) {
                    source->water_edge_flux.pop_back();
                } else {
                    source->clear_water_data();
                    if (y != 0) {
                        source->set_water_authority();
                    }
                    if (fault == 1) {
                        source->water_level_data = {1.0f};
                    } else if (fault == 2) {
                        source->has_water_sim.store(true);
                    } else if (fault == 3) {
                        source->current_water_resolution.store(3);
                    } else {
                        source->ticks_below_threshold = -1;
                    }
                }
                std::vector<std::string> errors;
                // The indexed writer validates records and can refuse a partial state
                // before it commits; either refusal keeps it out of a regional load.
                if (!saved.write(errors, indexed)) {
                    EXPECT_TRUE(indexed);
                    EXPECT_FALSE(errors.empty());
                    continue;
                }
                const auto bytes = saved.bytes();
                WorldStreamingState loaded;
                std::vector<IVec3> inventory;
                const std::unordered_set<ChunkID> retain_none;
                EXPECT_FALSE(saved.service.load_world(
                    loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
                ASSERT_FALSE(errors.empty());
                EXPECT_TRUE(loaded.empty());
                EXPECT_TRUE(inventory.empty());
                EXPECT_EQ(saved.bytes(), bytes);
            }
        }
    }
}

TEST(RegionalWaterMigration, ConflictingDormantOwnersSelectSurfaceOrFirstRecord) {
    for (const bool indexed : {false, true}) {
        for (const int destination_y : {0, 2}) {
            for (const bool active : {false, true}) {
                SCOPED_TRACE(indexed);
                SCOPED_TRACE(destination_y);
                SCOPED_TRACE(active);
                LegacyWaterSave saved;
                const auto source = saved.add({0, -2, 0});
                source->clear_water_data();
                source->current_water_resolution.store(0);
                source->set_water_authority();
                const auto destination = saved.add({0, destination_y, 0});
                if (!active) {
                    destination->clear_water_data();
                    destination->current_water_resolution.store(0);
                    destination->ticks_below_threshold = 1;
                }
                destination->set_water_authority();
                std::vector<std::string> errors;
                ASSERT_TRUE(saved.write(errors, indexed));
                const auto bytes = saved.bytes();
                WorldStreamingState loaded;
                std::vector<IVec3> inventory;
                const std::unordered_set<ChunkID> retain_none;
                ASSERT_TRUE(saved.service.load_world(
                    loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
                EXPECT_TRUE(errors.empty());
                const auto owner = loaded.find_chunk({0, 0, 0});
                ASSERT_NE(owner, nullptr);
                const auto expected = destination_y == 0 || destination->get_id() < source->get_id()
                                          ? destination
                                          : source;
                EXPECT_TRUE(owner->has_water_authority());
                EXPECT_TRUE(owner->same_water_state(*expected));
                const auto retired = loaded.find_chunk(source->get_id());
                ASSERT_NE(retired, nullptr);
                EXPECT_FALSE(retired->has_water_authority());
                EXPECT_EQ(saved.bytes(), bytes);
                ASSERT_TRUE(saved.save_dirty(loaded, errors));
                WorldStreamingState reopened;
                ASSERT_TRUE(saved.service.load_world(
                    reopened, saved.path(), errors, {}, nullptr, nullptr, nullptr, true));
                EXPECT_EQ(saved.service.world_hash(reopened), saved.service.world_hash(loaded));
            }
        }
    }
}

TEST(RegionalWaterMigration, InvalidLayersRefuseEvenWithValidSurfaceWater) {
    for (int fault = 0; fault < 6; ++fault) {
        SCOPED_TRACE(fault);
        LegacyWaterSave saved;
        const auto first = saved.add({0, -2, 0});
        const auto last = saved.add({0, 3, 0});
        saved.add({0, 0, 0}, 2345);
        if (fault == 0) {
            last->water_depth_mm.pop_back();
        } else if (fault == 1) {
            last->water_edge_flux.pop_back();
        } else if (fault == 2) {
            last->water_flow_data.clear();
        } else if (fault == 3) {
            last->water_sim_terrain_height.pop_back();
        } else if (fault == 4) {
            last->water_level_data.pop_back();
        } else {
            last->water_bed_mm.pop_back();
        }
        std::vector<std::string> errors;
        ASSERT_TRUE(saved.service.save_world(saved.original, saved.path(), &errors));
        WorldStreamingState legacy;
        ASSERT_TRUE(saved.service.load_world(legacy, saved.path(), errors));
        const auto hash = saved.service.world_hash(legacy);
        const auto bytes = saved.bytes();
        EXPECT_TRUE(WaterPersistence::WorldSaveService::has_world_save(saved.path()));
        EXPECT_TRUE(WaterPersistence::WorldSaveService::has_chunk_snapshot(saved.path()));
        EXPECT_TRUE(WaterPersistence::WorldSaveService::validate_save(saved.path(), &errors));
        EXPECT_TRUE(WaterPersistence::WorldSaveService::inspect_save(saved.path(), &errors));
        {
            WaterPersistence::WorldSaveService::SaveFactsScope facts(saved.path());
            EXPECT_TRUE(facts.validate(&errors));
            EXPECT_TRUE(WaterPersistence::WorldSaveService::has_world_save(saved.path()));
            EXPECT_TRUE(WaterPersistence::WorldSaveService::has_chunk_snapshot(saved.path()));
            EXPECT_TRUE(WaterPersistence::WorldSaveService::validate_save(saved.path(), &errors));
        }
        EXPECT_TRUE(errors.empty());
        EXPECT_EQ(saved.bytes(), bytes);
        WorldStreamingState refused;
        std::vector<IVec3> inventory;
        const std::unordered_set<ChunkID> retain_none;
        EXPECT_FALSE(saved.service.load_world(
            refused, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
        ASSERT_FALSE(errors.empty());
        EXPECT_TRUE(errors.back().starts_with("Saved-input admission refused:"));
        EXPECT_TRUE(refused.empty());
        EXPECT_TRUE(inventory.empty());
        EXPECT_EQ(saved.bytes(), bytes);
        EXPECT_TRUE(first->has_water_sim.load());
        EXPECT_EQ(first->water_depth_mm[0], 1000);
        errors.clear();
        ASSERT_TRUE(saved.service.load_world(legacy, saved.path(), errors));
        EXPECT_EQ(saved.service.world_hash(legacy), hash);
        EXPECT_EQ(saved.bytes(), bytes);
    }
}

TEST(RegionalWaterMigration, ValueEqualSignedZerosCoalesce) {
    LegacyWaterSave saved;
    saved.add({0, -1, 0})->max_water_delta_last_tick = -0.0f;
    saved.add({0, 1, 0})->max_water_delta_last_tick = 0.0f;
    std::vector<std::string> errors;
    ASSERT_TRUE(saved.write(errors));
    WorldStreamingState migrated;
    std::vector<IVec3> inventory;
    ASSERT_TRUE(saved.service.load_world(
        migrated, saved.path(), errors, {}, nullptr, &inventory, nullptr, true));
    const auto owner = migrated.find_chunk({0, 0, 0});
    ASSERT_NE(owner, nullptr);
    EXPECT_TRUE(owner->has_water_authority());
    EXPECT_EQ(owner->max_water_delta_last_tick, 0.0f);
    EXPECT_EQ(std::bit_cast<std::uint32_t>(owner->max_water_delta_last_tick), 0u);
    for (const int y : {-1, 1}) {
        const auto retired = migrated.find_chunk({0, y, 0});
        ASSERT_NE(retired, nullptr);
        EXPECT_FALSE(retired->has_water_authority());
        EXPECT_FALSE(retired->has_water_sim.load());
    }
}

TEST(RegionalWaterMigration, CanonicalOwnedRecordsKeepDormantAndInitializedState) {
    for (const bool indexed : {false, true}) {
        for (const bool initialized : {false, true}) {
            SCOPED_TRACE(indexed);
            SCOPED_TRACE(initialized);
            LegacyWaterSave saved;
            const auto owner = saved.add({0, 0, 0});
            if (!initialized) {
                owner->clear_water_data();
                owner->current_water_resolution.store(0);
            }
            owner->set_water_authority();
            std::vector<std::string> errors;
            ASSERT_TRUE(saved.write(errors, indexed));
            const auto bytes = saved.bytes();
            WorldStreamingState loaded;
            std::vector<IVec3> inventory;
            const std::unordered_set<ChunkID> retain_none;
            const auto decodes =
                WaterPersistence::WorldSaveService::chunk_record_decode_count_for_testing();
            ASSERT_TRUE(saved.service.load_world(
                loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
            if (indexed) {
                EXPECT_EQ(
                    WaterPersistence::WorldSaveService::chunk_record_decode_count_for_testing(),
                    decodes);
            }
            EXPECT_TRUE(loaded.empty());
            EXPECT_EQ(inventory, (std::vector<IVec3>{{0, 0, 0}}));
            const auto exact =
                WaterPersistence::WorldSaveService::read_chunk(saved.path(), {0, 0, 0});
            ASSERT_NE(exact.chunk, nullptr);
            EXPECT_TRUE(exact.chunk->has_water_authority());
            EXPECT_TRUE(exact.chunk->same_water_state(*owner));
            EXPECT_EQ(saved.bytes(), bytes);

            saved.add({0, 1, 0});
            ASSERT_TRUE(saved.write(errors, indexed));
            const auto legacy_bytes = saved.bytes();
            ASSERT_TRUE(saved.service.load_world(
                loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
            const auto migrated_owner = loaded.find_chunk({0, 0, 0});
            ASSERT_NE(migrated_owner, nullptr);
            EXPECT_TRUE(migrated_owner->same_water_state(*owner));
            EXPECT_EQ(saved.bytes(), legacy_bytes);
        }
    }
}

TEST(RegionalWaterMigration, OwnedCanonicalLegacyPayloadsStillRefuseIncompleteGrids) {
    for (int fault = 0; fault < 3; ++fault) {
        SCOPED_TRACE(fault);
        LegacyWaterSave saved;
        const auto owner = saved.add({0, 0, 0});
        owner->set_water_authority();
        if (fault == 0) {
            owner->water_flow_data.clear();
        } else if (fault == 1) {
            owner->water_edge_flux.pop_back();
        } else {
            owner->has_water_sim.store(false);
            owner->water_bed_mm.pop_back();
        }
        std::vector<std::string> errors;
        ASSERT_TRUE(saved.write(errors));
        const auto bytes = saved.bytes();
        WorldStreamingState loaded;
        ASSERT_TRUE(saved.service.load_world(loaded, saved.path(), errors));
        const auto legacy_hash = saved.service.world_hash(loaded);
        std::vector<IVec3> inventory;
        const std::unordered_set<ChunkID> retain_none;
        EXPECT_FALSE(saved.service.load_world(
            loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
        EXPECT_TRUE(loaded.empty());
        EXPECT_TRUE(inventory.empty());
        ASSERT_FALSE(errors.empty());
        EXPECT_TRUE(errors.back().starts_with("Saved-input admission refused:"));
        EXPECT_EQ(saved.bytes(), bytes);
        errors.clear();
        ASSERT_TRUE(saved.service.load_world(loaded, saved.path(), errors));
        EXPECT_EQ(saved.service.world_hash(loaded), legacy_hash);
    }
}

TEST(RegionalWaterMigration, FlagOffInventoryLoadsPreserveIndependentLayers) {
    for (const bool indexed : {false, true}) {
        LegacyWaterSave saved;
        const auto first = saved.add({0, -1, 0}, 1000);
        const auto second = saved.add({0, 1, 0}, 2000);
        std::vector<std::string> errors;
        ASSERT_TRUE(saved.write(errors, indexed));
        const auto bytes = saved.bytes();
        WorldStreamingState loaded;
        std::vector<IVec3> inventory;
        ASSERT_TRUE(
            saved.service.load_world(loaded, saved.path(), errors, {}, nullptr, &inventory));
        EXPECT_EQ(loaded.size(), 2u);
        EXPECT_EQ(loaded.find_chunk({0, 0, 0}), nullptr);
        for (const auto& source : {first, second}) {
            const auto restored = loaded.find_chunk(source->get_id());
            ASSERT_NE(restored, nullptr);
            EXPECT_TRUE(restored->same_water_state(*source));
            EXPECT_FALSE(restored->has_pending_water_retirement());
        }
        EXPECT_EQ(saved.bytes(), bytes);
    }
}

TEST(RegionalWaterMigration, WaterOnlyOwnersSurviveEntryGenerationAndIncrementalSave) {
    for (const bool threaded : {false, true}) {
        SCOPED_TRACE(threaded);
        JobSystem jobs;
        if (threaded)
            jobs.startup(1);
        LegacyWaterSave saved;
        const auto source = saved.add({0, 2, 0});
        std::vector<std::string> errors;
        ASSERT_TRUE(saved.write(errors));
        WorldStreamingState migrated;
        // Migration is independent of inventory collection in either direction.
        ASSERT_TRUE(saved.service.load_world(
            migrated, saved.path(), errors, {}, nullptr, nullptr, nullptr, true));
        const auto owner = migrated.find_chunk({0, 0, 0});
        ASSERT_NE(owner, nullptr);
        ASSERT_TRUE(owner->sdf_data.empty());
        SHIELD_WorldSystem shield(threaded ? &jobs : nullptr, nullptr, TerrainGenParams{}, 1337);
        shield.set_durable_residency(true);
        owner->set_state(ChunkState::Loading); // ordinary adoption cannot publish a live backfill
        ASSERT_TRUE(shield.adopt_streamed_chunk(owner));
        EXPECT_EQ(owner->get_state(), ChunkState::Loading);
        const std::vector<IVec3> entry{{0, 0, 0}};
        const auto digest = saved.service.region_simulation_digest(
            saved.path(), {0, 0}, migrated.snapshot_chunks());
        owner->set_state(ChunkState::Loading);
        const auto retired = migrated.find_chunk({0, 2, 0});
        ASSERT_NE(retired, nullptr);
        retired->set_state(ChunkState::Loading); // retirement also cannot prove worker quiescence
        ASSERT_TRUE(shield.adopt_streamed_chunk(retired));
        EXPECT_EQ(retired->get_state(), ChunkState::Loading);
        retired->set_state(ChunkState::Loading);
        EXPECT_EQ(saved.service.region_simulation_digest(
                      saved.path(), {0, 0}, migrated.snapshot_chunks()),
                  digest);
        EXPECT_EQ(shield.authority_region_keys(), (std::vector<std::pair<i32, i32>>{{0, 0}}));
        retired->set_state(ChunkState::Idle);
        owner->set_state(ChunkState::Idle);
        shield.dispatch_generation_jobs(entry);
        shield.dispatch_generation_jobs(entry); // also safe before worker publication
        shield.wait_for_admitted_streaming_jobs();
        shield.dispatch_generation_jobs(entry); // a repeated entry is harmless
        shield.wait_for_admitted_streaming_jobs();
        EXPECT_EQ(shield.find_streamed_chunk({0, 0, 0}), owner);
        EXPECT_EQ(owner->sdf_data.size(), 17u * 17u * 17u);
        EXPECT_TRUE(owner->has_water_authority());
        EXPECT_TRUE(owner->same_water_state(*source));
        WorldStreamingState entered;
        for (const auto& chunk : shield.snapshot_authoritative_chunks())
            entered.insert_chunk(chunk);
        ASSERT_TRUE(saved.service.save_dirty_chunks(entered, saved.path(), &errors).saved);
        WorldStreamingState reopened;
        ASSERT_TRUE(saved.service.load_world(
            reopened, saved.path(), errors, {}, nullptr, nullptr, nullptr, true));
        const auto restored = reopened.find_chunk({0, 0, 0});
        ASSERT_NE(restored, nullptr);
        EXPECT_TRUE(restored->same_water_state(*source));
    }
}

TEST(RegionalWaterMigration, RetirementSurvivesBackfillPromotionAndAbortedIncrementalSave) {
    for (const bool threaded : {false, true}) {
        SCOPED_TRACE(threaded);
        JobSystem jobs;
        if (threaded)
            jobs.startup(1);
        TerrainGenParams params{};
        params.height_offset = 128.0f;
        params.island_mask_enabled = false;
        params.lakes_enabled = false;
        params.structures_enabled = false;
        SHIELD_WorldSystem shield(threaded ? &jobs : nullptr, nullptr, params, 1337);
        shield.debug_set_streaming_radius_cap(1);
        const float height = shield.GetTerrainHeightAt(8.0f, 8.0f);
        const IVec3 layer(0, static_cast<int>(std::floor(height / CHUNK_SIZE_Y)), 0);
        ASSERT_NE(layer.y, 0);
        LegacyWaterSave saved;
        saved.add(layer)->set_water_authority();
        std::vector<std::string> errors;
        ASSERT_TRUE(saved.write(errors));
        WorldStreamingState migrated;
        ASSERT_TRUE(saved.service.load_world(
            migrated, saved.path(), errors, {}, nullptr, nullptr, nullptr, true));
        const auto retired = migrated.find_chunk(layer);
        ASSERT_NE(retired, nullptr);
        ASSERT_TRUE(retired->has_pending_water_retirement());
        shield.GenerateChunkData(*retired, 2); // coarse terrain backfill
        EXPECT_TRUE(retired->is_voxel_data_dirty());
        EXPECT_TRUE(retired->has_pending_water_retirement());
        retired->current_lod.store(1);
        retired->set_state(ChunkState::Idle);
        ASSERT_TRUE(shield.adopt_streamed_chunk(retired));
        entt::registry registry;
        shield.update(registry, {Vec3(8.0f, height + 2.0f, 8.0f)}, nullptr);
        shield.wait_for_promotion_jobs();
        ASSERT_GT(shield.promotion_dispatch_totals().chunks, 0u);
        ASSERT_EQ(retired->sdf_data.size(), 17u * 17u * 17u);
        EXPECT_TRUE(retired->has_pending_water_retirement());
        EXPECT_TRUE(retired->is_voxel_data_dirty());
        shield.wait_for_streaming_jobs();
        const auto bytes = saved.bytes();
        {
            WaterPersistence::SaveTransaction transaction(
                saved.path(), 0, {}, &WaterPersistence::WorldSaveService::member_digest);
            ASSERT_TRUE(transaction.begin(&errors));
            ASSERT_TRUE(saved.service.save_dirty_chunks(migrated, saved.path(), &errors).saved);
        }
        EXPECT_EQ(saved.bytes(), bytes);
        EXPECT_TRUE(retired->has_pending_water_retirement());
        EXPECT_TRUE(retired->is_voxel_data_dirty());
        ASSERT_TRUE(saved.service.save_dirty_chunks(migrated, saved.path(), &errors).saved);
        EXPECT_FALSE(retired->has_pending_water_retirement());
        EXPECT_FALSE(retired->is_voxel_data_dirty());
        const auto owner = migrated.find_chunk({0, 0, 0});
        ASSERT_NE(owner, nullptr);
        ++owner->water_depth_mm[0];
        owner->mark_water_data_dirty();
        // A later canonical evolution must not encounter stale legacy water.
        ASSERT_TRUE(saved.service.save_dirty_chunks(migrated, saved.path(), &errors).saved);
        WorldStreamingState reopened;
        ASSERT_TRUE(saved.service.load_world(
            reopened, saved.path(), errors, {}, nullptr, nullptr, nullptr, true));
        const auto restored = reopened.find_chunk(layer);
        ASSERT_NE(restored, nullptr);
        EXPECT_FALSE(restored->has_simulation_authority());
        EXPECT_FALSE(restored->has_water_sim.load());
        const auto restored_owner = reopened.find_chunk({0, 0, 0});
        ASSERT_NE(restored_owner, nullptr);
        EXPECT_TRUE(restored_owner->same_water_state(*owner));
    }
}

TEST(RegionalWaterMigration, DirtyPlaceholdersStillRestoreCommittedAuthorityOrFailStop) {
    for (int fault = 0; fault < 5; ++fault) {
        SCOPED_TRACE(fault);
        SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
        shield.set_durable_residency(true);
        const IVec3 coords(0, 2, 0);
        const auto placeholder = std::make_shared<Chunk>(coords);
        placeholder->mark_dirty_for_save();
        placeholder->set_state(ChunkState::Loading);
        ASSERT_FALSE(placeholder->needs_authority());
        ASSERT_TRUE(shield.adopt_streamed_chunk(placeholder));
        auto committed = std::make_shared<Chunk>(fault == 3 ? IVec3(1, 2, 0) : coords);
        if (fault != 4) {
            committed->sdf_data.assign(17u * 17u * 17u, -1.0f);
            committed->mark_sdf_loaded_or_edited();
        }
        int reads = 0;
        shield.remember_durable_chunks({coords});
        shield.set_durable_chunk_loader(
            [&](const IVec3&) -> std::shared_ptr<Chunk> {
                ++reads;
                if (fault == 1)
                    return nullptr;
                if (fault == 2)
                    throw std::runtime_error("unreadable durable record");
                return committed;
            },
            {});
        EXPECT_TRUE(shield.restore_authoritative_chunk(coords));
        EXPECT_EQ(reads, 1);
        EXPECT_EQ(shield.durable_read_failed(), fault != 0);
        EXPECT_EQ(shield.find_streamed_chunk(coords), fault == 0 ? committed : placeholder);
        EXPECT_TRUE(shield.restore_authoritative_chunk(coords));
        EXPECT_EQ(reads, 1);
    }
}

TEST(RegionalWaterMigration, DurableRefusalDoesNotStrandEarlierGenerationRequests) {
    for (const bool threaded : {false, true}) {
        JobSystem jobs;
        if (threaded)
            jobs.startup(1);
        SHIELD_WorldSystem shield(threaded ? &jobs : nullptr, nullptr, TerrainGenParams{}, 1337);
        shield.set_durable_residency(true);
        shield.remember_durable_chunks({{1, 0, 0}});
        shield.set_durable_chunk_loader(
            [](const IVec3&) -> std::shared_ptr<Chunk> { return nullptr; }, {});
        shield.dispatch_generation_jobs(std::vector<IVec3>{{0, 0, 0}, {1, 0, 0}});
        shield.wait_for_admitted_streaming_jobs();
        EXPECT_TRUE(shield.durable_read_failed());
        const auto generated = shield.find_streamed_chunk({0, 0, 0});
        ASSERT_NE(generated, nullptr);
        EXPECT_EQ(generated->get_state(), ChunkState::Idle);
        EXPECT_EQ(generated->sdf_data.size(), 17u * 17u * 17u);
        EXPECT_EQ(shield.find_streamed_chunk({1, 0, 0}), nullptr);
    }
}

TEST(RegionalWaterMigration, LargeDryLegacySaveDoesNotConsumeWaterCandidateBudget) {
    LegacyWaterSave saved;
    for (int y = 0; y < 4097; ++y) {
        saved.original.get_or_create_chunk({0, y - 2048, 0});
    }
    std::vector<std::string> errors;
    ASSERT_TRUE(saved.write(errors));
    const auto bytes = saved.bytes();
    const std::unordered_set<ChunkID> retain_none;
    for (const bool regional_water : {false, true}) {
        WorldStreamingState loaded;
        std::vector<IVec3> inventory;
        std::stop_source cancelled;
        cancelled.request_stop();
        EXPECT_FALSE(saved.service.load_world(loaded,
                                              saved.path(),
                                              errors,
                                              cancelled.get_token(),
                                              &retain_none,
                                              &inventory,
                                              nullptr,
                                              regional_water));
        EXPECT_TRUE(loaded.empty());
        EXPECT_TRUE(inventory.empty());
        ASSERT_FALSE(errors.empty());
        EXPECT_EQ(errors.back(), "Saved-world validation cancelled.");
        EXPECT_EQ(saved.bytes(), bytes);
        errors.clear();
        ASSERT_TRUE(saved.service.load_world(
            loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, regional_water));
        EXPECT_TRUE(loaded.empty());
        EXPECT_TRUE(inventory.empty());
        EXPECT_EQ(saved.bytes(), bytes);
    }
}

TEST(RegionalWaterMigration, WaterCandidateCapRefusesWithoutChangingLegacyBytes) {
    LegacyWaterSave saved;
    for (int y = 0; y < 4096; ++y) {
        saved.add({0, y - 2048, 0});
    }
    std::vector<std::string> errors;
    ASSERT_TRUE(saved.write(errors));
    WorldStreamingState loaded;
    std::vector<IVec3> inventory;
    const std::unordered_set<ChunkID> retain_none;
    ASSERT_TRUE(saved.service.load_world(
        loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
    saved.add({0, 2048, 0});
    ASSERT_TRUE(saved.write(errors));
    const auto bytes = saved.bytes();
    // Inventory collection promotes legacy water authority even with regional
    // migration disabled. Compare retries against that established load contract.
    WorldStreamingState baseline;
    ASSERT_TRUE(saved.service.load_world(baseline, saved.path(), errors, {}, nullptr, &inventory));
    const auto legacy_hash = saved.service.world_hash(baseline);
    EXPECT_EQ(baseline.size(), saved.original.size());
    for (const auto& source : saved.original.snapshot_chunks()) {
        const auto restored = baseline.find_chunk(source->get_id());
        ASSERT_NE(restored, nullptr);
        EXPECT_TRUE(restored->has_water_authority());
        EXPECT_TRUE(restored->same_water_state(*source));
    }
    EXPECT_FALSE(saved.service.load_world(
        loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
    ASSERT_FALSE(errors.empty());
    EXPECT_NE(errors.back().find("legacy water migration cap"), std::string::npos);
    EXPECT_TRUE(loaded.empty());
    EXPECT_TRUE(inventory.empty());
    EXPECT_EQ(saved.bytes(), bytes);
    errors.clear();
    ASSERT_TRUE(saved.service.load_world(loaded, saved.path(), errors, {}, nullptr, &inventory));
    EXPECT_EQ(saved.service.world_hash(loaded), legacy_hash);
}

TEST(RegionalWaterMigration, EmptyWorldAndIncompleteColdDestinationPreserveBytes) {
    for (const bool indexed : {false, true}) {
        SCOPED_TRACE(indexed);
        LegacyWaterSave saved;
        std::vector<std::string> errors;
        ASSERT_TRUE(saved.write(errors, indexed));
        WorldStreamingState loaded;
        std::vector<IVec3> inventory;
        const std::unordered_set<ChunkID> retain_none;
        const auto empty_bytes = saved.bytes();
        ASSERT_TRUE(saved.service.load_world(
            loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
        EXPECT_TRUE(loaded.empty());
        EXPECT_EQ(saved.bytes(), empty_bytes);
        saved.add({0, 1, 0});
        const auto partial = saved.original.get_or_create_chunk({0, 0, 0});
        partial->water_level_data = {1.0f};
        ASSERT_TRUE(saved.write(errors, indexed));
        const auto bytes = saved.bytes();
        ASSERT_TRUE(saved.service.load_world(loaded, saved.path(), errors));
        const auto legacy_hash = saved.service.world_hash(loaded);
        EXPECT_FALSE(saved.service.load_world(
            loaded, saved.path(), errors, {}, &retain_none, &inventory, nullptr, true));
        ASSERT_FALSE(errors.empty());
        EXPECT_TRUE(errors.back().starts_with("Saved-input admission refused:"));
        EXPECT_TRUE(loaded.empty());
        EXPECT_EQ(saved.bytes(), bytes);
        errors.clear();
        ASSERT_TRUE(saved.service.load_world(loaded, saved.path(), errors));
        EXPECT_EQ(saved.service.world_hash(loaded), legacy_hash);
    }
}
} // namespace

namespace {
void PrepareWaterSession(world::GameSession& session,
                         const TestSupport::HeadlessRoot& root,
                         JobSystem& jobs) {
    session.SetJobSystem(&jobs);
    session.SetRootPath(root.root_string());
    session.SetActiveRegionsEnabled(true);
    session.SetWeatherRainEnabled(false);
    ASSERT_TRUE(session.CreateTransientWorld("Water events", "777", "default"));
    session.GetWorldSystem()->debug_set_waterfall_crest_columns({});
    // All kSimulationRingColumns anchored columns fit the budget at this resolution,
    // so the source column is funded on both sides of the callback boundary.
    session.GetWorldSystem()->SetWaterSimResolution(8);
    session.SetReplicatedSimulationAnchors({Vec3(40, 0, 40)});
    ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault());
    ASSERT_EQ(session.GetWaterSystem()->regional_work().visits.size(),
              Systems::RegionalWater::kSimulationRingColumns);
}

TEST(RegionalWaterSession, BudgetMeasuresEveryRegionPhaseOnEveryTick) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
    ASSERT_NO_FATAL_FAILURE(PrepareWaterSession(session, root, jobs));
    constexpr std::uint64_t ticks = 4;
    session.SetSimBudgetTelemetryEnabled(true);
    for (std::uint64_t tick = 0; tick < ticks; ++tick)
        ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault());
    const auto& budget = session.GetSimBudgetTelemetry();
    using luminumbra::simulation::SimRegionStage;
    for (const auto stage : {SimRegionStage::RegionSchedule,
                             SimRegionStage::FieldPages,
                             SimRegionStage::RegionalWater}) {
        SCOPED_TRACE(static_cast<int>(stage));
        EXPECT_EQ(budget.Summarize(stage).samples, ticks);
    }
    EXPECT_GT(budget.Summarize(SimRegionStage::RegionSchedule).work_total, 0u);
    EXPECT_GT(budget.Summarize(SimRegionStage::RegionalWater).work_total, 0u);
}

TEST(RegionalWaterSession, CallbackSourcesAffectCurrentTickWithActiveAndIdleFoliage) {
    for (const bool remove : {false, true}) {
        for (const bool deferred : {false, true}) {
            SCOPED_TRACE(::testing::Message() << remove << ',' << deferred);
            const TestSupport::HeadlessRoot root;
            JobSystem jobs;
            jobs.startup(1);
            const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
            world::GameSession idle(profile, world::GameSession::AuthorityProfileTestOnly{});
            world::GameSession active(profile, world::GameSession::AuthorityProfileTestOnly{});
            for (auto* session : {&idle, &active}) {
                ASSERT_NO_FATAL_FAILURE(PrepareWaterSession(*session, root, jobs));
                auto& registry = session->GetRegistry();
                if (session == &active) {
                    TestSupport::ClockTestPlant(registry, Vec3(24, 0, 24));
                }
                const auto source = registry.create();
                registry.emplace<Components::TransformComponent>(source).position =
                    Vec3(24, -100, 24);
                if (remove) {
                    registry.emplace<Components::FlowingWaterSourceComponent>(source).flow_rate =
                        1.0f;
                }
                int callbacks = 0;
                session->GetSimulationEventBus().subscribe([&, session, source](const auto&) {
                    ++callbacks;
                    EXPECT_EQ(session->GetFoliageRegistryPublications(),
                              session == &active ? 1u : 0u);
                    if (remove) {
                        session->GetRegistry().remove<Components::FlowingWaterSourceComponent>(
                            source);
                    } else {
                        session->GetRegistry()
                            .emplace<Components::FlowingWaterSourceComponent>(source)
                            .flow_rate = 1.0f;
                    }
                });
                session->GetSimulationEventBus().publish(2, "water.source", "");
                std::vector<ChunkID> observations;
                session->GetWorldSystem()->SetWaterAuthorityObserver([&](const IVec3& coords) {
                    observations.push_back(Chunk::calculate_id(coords));
                });
                const auto inputs = session->GetWorldSystem()->water_authority_input_items();
                ASSERT_EQ(session->TickSimulation(SECONDS_PER_TICK, deferred), 1u);
                session->GetWorldSystem()->SetWaterAuthorityObserver({});
                ASSERT_FALSE(session->GetRegionSchedulerFault());
                EXPECT_EQ(callbacks, 1);
                const auto& work = session->GetWaterSystem()->regional_work();
                EXPECT_FALSE(work.visits.empty());
                if (remove) {
                    EXPECT_EQ(work.source_mm, 0);
                } else {
                    EXPECT_GT(work.source_mm, 0);
                }
                EXPECT_EQ(session->GetWorldSystem()->water_authority_input_items() - inputs,
                          observations.size());
                if (deferred) {
                    EXPECT_TRUE(observations.empty());
                }
                std::sort(observations.begin(), observations.end());
                EXPECT_EQ(std::adjacent_find(observations.begin(), observations.end()),
                          observations.end());
                std::uint64_t completed = 0;
                for (const auto& [key, units] : session->GetActiveRegionLedger().completed_work()) {
                    (void)key;
                    completed += units;
                }
                EXPECT_GT(completed, work.water_cells);
                if (deferred) {
                    session->GetWorldSystem()->sync_water_authority();
                }
            }
            EXPECT_EQ(idle.GetWaterSystem()->regional_work(),
                      active.GetWaterSystem()->regional_work());
            EXPECT_EQ(idle.ComputeChunkStateHash(), active.ComputeChunkStateHash());
        }
    }
}

TEST(RegionalWaterSession, StagedSourceDeathPrecedesCurrentTickWater) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
    ASSERT_NO_FATAL_FAILURE(PrepareWaterSession(session, root, jobs));
    auto& registry = session.GetRegistry();
    const auto plant = TestSupport::ClockTestPlant(registry, Vec3(24, 0, 24));
    registry.patch<Components::PlantGrowthComponent>(plant, [](auto& growth) {
        growth.stage = static_cast<std::uint8_t>(Components::PlantStage::Fruiting);
    });
    registry.emplace<Components::CropLifecycleComponent>(plant).lifespan_ticks = 1;
    registry.emplace<Components::FlowingWaterSourceComponent>(plant).flow_rate = 1.0f;
    ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault());
    EXPECT_EQ(session.GetFoliageRegistryPublications(), 1u);
    EXPECT_FALSE(registry.valid(plant));
    ExecutionTrace passes;
    for (const auto* pass : {"crops.collect", "crops.ripen", "crops.germinate", "crops.remove"})
        passes.record("pass", "ecology.crops", pass);
    EXPECT_EQ(session.GetCropScheduleTraceHash(), passes.hash());
    EXPECT_FALSE(session.GetWaterSystem()->regional_work().visits.empty());
    EXPECT_EQ(session.GetWaterSystem()->regional_work().source_mm, 0);
}

TEST(RegionalWaterSession, CallbackFaultsStopBeforeWaterOnBothFoliagePaths) {
    for (const bool foliage : {false, true}) {
        for (int failure = 0; failure < 3; ++failure) {
            SCOPED_TRACE(::testing::Message() << foliage << ',' << failure);
            const TestSupport::HeadlessRoot root;
            JobSystem jobs;
            jobs.startup(1);
            const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
            world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
            ASSERT_NO_FATAL_FAILURE(PrepareWaterSession(session, root, jobs));
            if (foliage) {
                TestSupport::ClockTestPlant(session.GetRegistry(), Vec3(24, 0, 24));
            }
            auto* shield = session.GetWorldSystem();
            const auto before = session.GetWaterSystem()->regional_work();
            ASSERT_FALSE(before.visits.empty());
            const auto owner =
                shield->find_authoritative_chunk(Chunk::decode_id(before.visits.front()));
            ASSERT_NE(owner, nullptr);
            const auto water_before = Snapshot(*owner);
            shield->remember_durable_chunks({{100, 0, 100}});
            int callbacks = 0;
            session.GetSimulationEventBus().subscribe([&](const auto&) {
                ++callbacks;
                if (failure == 0) {
                    throw std::runtime_error("water event refused");
                }
                if (failure == 1) {
                    throw 7;
                }
                // Missing committed storage latches through the session's installed
                // fault callback and returns normally to the event subscriber.
                EXPECT_EQ(shield->find_authoritative_chunk({100, 0, 100}), nullptr);
                EXPECT_TRUE(session.GetRegionSchedulerFault());
            });
            session.GetSimulationEventBus().publish(2, "water.fault", "");
            ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
            ASSERT_TRUE(session.GetRegionSchedulerFault());
            EXPECT_EQ(callbacks, 1);
            EXPECT_EQ(session.GetWaterSystem()->regional_work(), before);
            EXPECT_EQ(Snapshot(*owner), water_before);
            EXPECT_EQ(session.TickSimulation(SECONDS_PER_TICK), 0u);
        }
    }
}
} // namespace

namespace {
TEST(RegionalWaterPersistence, StrictWaterRefusesMalformedPresentArraysBeforeInsertion) {
    namespace P = Luminumbra::Persistence;
    WorldStreamingState original;
    auto chunk = original.get_or_create_chunk({-1, 0, 2});
    FillWater(*chunk, 4);
    chunk->water_flow_data.assign(16, Vec2(0.1f, -0.2f));
    chunk->water_sim_terrain_height.assign(16, -0.1f);
    const auto snapshot =
        nlohmann::json::parse(P::SerializeWorldStreamingStateSnapshotJson(original));
    const std::vector<std::pair<std::string, nlohmann::json>> changes{
        {"/water_depth_mm/0", -1},
        {"/water_depth_mm/0", 2147483648ULL},
        {"/water_bed_mm/0", -2147483649LL},
        {"/water_edge_flux/0", 1.5},
        {"/water_depth_mm", std::vector<int>(15, 0)},
        {"/water_bed_mm", std::vector<int>(17, 0)},
        {"/water_edge_flux", std::vector<int>(31, 0)},
        {"/water_level_data", std::vector<float>(1025, 0.0f)},
        {"/water_flow_data", nlohmann::json::array({{{"x", 0}, {"y", "invalid"}}})},
        {"/water_sim_terrain_height", std::vector<float>(1025, 0.0f)},
        {"/water_level_data/0", 1e100},
        {"/water_flow_data/0/x", 1e100},
        {"/water_flow_data/0/y", -1e100},
        {"/water_sim_terrain_height/0", 1e100},
        {"/water_level_data/0", nullptr},
        {"/water_depth_mm", std::vector<int>(1025, 0)},
        {"/water_edge_flux", std::vector<int>(2049, 0)}};
    for (const auto& [pointer, replacement] : changes) {
        SCOPED_TRACE(pointer);
        auto malformed = snapshot;
        // A valid first record must also be cleared when a later record fails.
        malformed["chunks"].push_back(malformed["chunks"][0]);
        malformed["chunks"][0]["coords"] = {{"x", 0}, {"y", 0}, {"z", 0}};
        malformed["chunks"][0]["chunk_id"] = Chunk::calculate_id({0, 0, 0});
        malformed["chunk_count"] = 2;
        malformed["chunks"][1][nlohmann::json::json_pointer(pointer)] = replacement;
        WorldStreamingState restored;
        std::vector<std::string> errors;
        EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
            malformed.dump(), restored, errors, {.strict_water = true}));
        EXPECT_EQ(restored.size(), 0u);
        ASSERT_FALSE(errors.empty());
        EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
    }
    for (const char* field : {"water_depth_mm", "water_bed_mm"}) {
        auto missing = snapshot;
        missing["chunks"][0].erase(field);
        WorldStreamingState restored;
        std::vector<std::string> errors;
        EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
            missing.dump(), restored, errors, {.strict_water = true}));
        EXPECT_EQ(restored.size(), 0u);
        ASSERT_FALSE(errors.empty());
        EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
    }
}

TEST(RegionalWaterPersistence, StrictWaterAcceptsDormantActiveSleepingOffAndPromotedWriters) {
    namespace P = Luminumbra::Persistence;
    for (const int resolution : {0, 2, 4, 8, 16, 32}) {
        for (int shape = 0; shape < 8; ++shape) {
            SCOPED_TRACE(resolution);
            SCOPED_TRACE(shape);
            WorldStreamingState original;
            const auto chunk = original.get_or_create_chunk({0, 0, 0});
            chunk->current_water_resolution.store(resolution);
            const auto cells =
                static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
            if (shape == 1) {
                // Dormant authority can precede bed, flux, and mirror initialization.
                chunk->water_depth_mm = {123};
                chunk->mark_water_data_dirty();
            } else if (shape == 2) {
                chunk->water_depth_mm.assign(cells, 123);
                chunk->water_bed_mm.assign(cells, -100);
                chunk->water_level_data = {0.023f};
                chunk->water_flow_data.assign(2, Vec2(0.1f, -0.2f));
                chunk->water_sim_terrain_height.assign(3, -0.1f);
            } else if (shape >= 3) {
                FillWater(*chunk, resolution);
                chunk->water_flow_data.assign(cells, Vec2(0.1f, -0.2f));
                chunk->water_sim_terrain_height.assign(cells, -0.1f);
                if (shape == 3) {
                    chunk->water_depth_mm.clear();
                    chunk->water_bed_mm.clear();
                    chunk->water_edge_flux.clear();
                } else if (shape == 5) {
                    chunk->is_water_sleeping.store(true);
                } else if (shape == 6) {
                    chunk->mark_water_data_dirty();
                    chunk->water_level_data.clear();
                    chunk->water_flow_data.clear();
                    chunk->water_sim_terrain_height.clear();
                } else if (shape == 7) {
                    WaterSystem water(nullptr, nullptr);
                    ASSERT_TRUE(water.ResizeSimulationGrid(*chunk, WaterDetailLevel::Off));
                }
            }
            const auto encoded = P::SerializeChunkRecordPayloadJson(*chunk);
            for (const auto& bytes : {P::SerializeWorldStreamingStateSnapshotJson(original),
                                      P::SerializeChunkAuthoritySnapshotJson(*chunk),
                                      encoded}) {
                WorldStreamingState restored;
                std::vector<std::string> errors;
                ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
                    bytes, restored, errors, {.strict_water = true}))
                    << (errors.empty() ? "" : errors.front());
                const auto actual = restored.find_chunk({0, 0, 0});
                ASSERT_NE(actual, nullptr);
                EXPECT_TRUE(actual->same_water_state(*chunk));
            }
        }
    }
}

TEST(RegionalWaterPersistence, WaterObservationKeepsLegacyLoadsPermissiveAndStrictLoadsRefusing) {
    namespace P = Luminumbra::Persistence;
    for (const bool active : {false, true}) {
        for (int fault = 0; fault < 7; ++fault) {
            SCOPED_TRACE(active);
            SCOPED_TRACE(fault);
            WorldStreamingState original;
            const auto chunk = original.get_or_create_chunk({0, 0, 0});
            FillWater(*chunk, 4);
            chunk->has_water_sim.store(active);
            auto json =
                nlohmann::json::parse(P::SerializeWorldStreamingStateSnapshotJson(original));
            auto& water = json["chunks"][0];
            if (fault == 1) {
                water["water_depth_mm"][0] = -1;
            } else if (fault == 2) {
                water["water_edge_flux"].erase(water["water_edge_flux"].begin());
            } else if (fault == 3) {
                water.erase("water_depth_mm");
                water.erase("water_bed_mm");
                water.erase("water_edge_flux");
            } else if (fault == 4) {
                water.erase("water_edge_flux");
            } else if (fault == 5) {
                water["water_depth_mm"].push_back(0);
                water["chunk_id"] = Chunk::calculate_id({1, 0, 0});
            }
            const auto bytes = fault == 6 ? std::string("{") : json.dump();
            const bool loadable = fault < 5;
            const bool valid = loadable && fault != 1 && fault != 2;
            bool observed = true;
            WorldStreamingState restored;
            std::vector<std::string> errors;
            EXPECT_EQ(P::LoadWorldStreamingStateSnapshotJson(
                          bytes, restored, errors, {.strict_water_valid = &observed}),
                      loadable);
            EXPECT_EQ(observed, valid);
            errors.clear();
            EXPECT_EQ(P::LoadWorldStreamingStateSnapshotJson(
                          bytes, restored, errors, {.strict_water = true}),
                      valid);
            if (!valid) {
                EXPECT_TRUE(restored.empty());
                EXPECT_FALSE(errors.empty());
            }
        }
    }
}

TEST(RegionalWaterPersistence, MalformedEncodedWaterIsObservedAndRefusedBeforeSimulationUse) {
    namespace P = Luminumbra::Persistence;
    enum class Fault {
        OversizedGrid,
        BedSizeMismatch,
        FluxLength,
        NegativeDepth,
        None
    };
    for (const Fault fault : {Fault::OversizedGrid,
                              Fault::BedSizeMismatch,
                              Fault::FluxLength,
                              Fault::NegativeDepth,
                              Fault::None}) {
        SCOPED_TRACE(static_cast<int>(fault));
        const bool malformed = fault != Fault::None;
        Chunk chunk({0, 0, 0});
        FillWater(chunk, 4);
        // Complete live state: the gates below also require the flow and terrain mirrors.
        chunk.water_flow_data.assign(16, Vec2(0.0f));
        chunk.water_sim_terrain_height.assign(16, 1.0f);
        if (fault == Fault::OversizedGrid) {
            // One cell more than the 32 * 32 bound, with every integer grid mutually consistent.
            chunk.water_depth_mm.assign(1025u, 1000);
            chunk.water_bed_mm.assign(1025u, 1000);
            chunk.water_edge_flux.assign(2050u, 0);
        } else if (fault == Fault::BedSizeMismatch) {
            chunk.water_bed_mm.pop_back();
        } else if (fault == Fault::FluxLength) {
            chunk.water_edge_flux.pop_back();
        } else if (fault == Fault::NegativeDepth) {
            chunk.water_depth_mm.front() = -1;
        }
        bool written_valid = !malformed;
        const auto bytes = P::SerializeChunkRecordPayloadJson(chunk, &written_valid);
        EXPECT_EQ(written_valid, !malformed);

        // Legacy-compatible loads still decode an encoded record, but never report it as valid.
        WorldStreamingState restored;
        std::vector<std::string> errors;
        bool observed = !malformed;
        ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
            bytes, restored, errors, {.strict_water_valid = &observed}))
            << (errors.empty() ? "" : errors.front());
        EXPECT_EQ(observed, !malformed);
        const auto decoded = restored.find_chunk({0, 0, 0});
        ASSERT_NE(decoded, nullptr);
        EXPECT_TRUE(decoded->same_water_state(chunk));
        // Every consumer that admits water into the simulation asks one of these gates first.
        EXPECT_EQ(P::HasValidWaterPersistenceState(*decoded), !malformed);
        EXPECT_EQ(P::HasValidWaterColumnState(*decoded), !malformed);
        EXPECT_EQ(decoded->has_complete_water_state(), !malformed);

        // Indexed admission refuses the same record with a clear error and no partial state.
        WorldStreamingState strict;
        errors.clear();
        EXPECT_EQ(
            P::LoadWorldStreamingStateSnapshotJson(bytes, strict, errors, {.strict_water = true}),
            !malformed);
        if (malformed) {
            EXPECT_TRUE(strict.empty());
            ASSERT_FALSE(errors.empty());
            EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
        } else {
            EXPECT_TRUE(errors.empty());
            ASSERT_NE(strict.find_chunk({0, 0, 0}), nullptr);
            EXPECT_TRUE(strict.find_chunk({0, 0, 0})->same_water_state(chunk));
        }
    }
}

TEST(RegionalWaterPersistence, StrictWaterPreservesMissingJsonIntegerDefaults) {
    namespace P = Luminumbra::Persistence;
    for (const bool missing_pair : {false, true}) {
        SCOPED_TRACE(missing_pair);
        WorldStreamingState original;
        const auto chunk = original.get_or_create_chunk({0, 0, 0});
        FillWater(*chunk, 4);
        auto json = nlohmann::json::parse(P::SerializeWorldStreamingStateSnapshotJson(original));
        auto& water = json["chunks"][0];
        water.erase("water_edge_flux");
        if (missing_pair) {
            water.erase("water_depth_mm");
            water.erase("water_bed_mm");
        }
        WorldStreamingState restored;
        std::vector<std::string> errors;
        ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
            json.dump(), restored, errors, {.strict_water = true}))
            << (errors.empty() ? "" : errors.front());
        const auto actual = restored.find_chunk({0, 0, 0});
        ASSERT_NE(actual, nullptr);
        EXPECT_EQ(actual->water_depth_mm,
                  missing_pair ? std::vector<std::int32_t>{} : chunk->water_depth_mm);
        EXPECT_EQ(actual->water_bed_mm,
                  missing_pair ? std::vector<std::int32_t>{} : chunk->water_bed_mm);
        EXPECT_EQ(actual->water_edge_flux, std::vector<std::int32_t>(missing_pair ? 0u : 32u, 0));
    }
}

TEST(RegionalWaterPersistence, StrictWaterAcceptsHistoricalEmptyFluxForBothArrayEncodings) {
    namespace P = Luminumbra::Persistence;
    WorldStreamingState original;
    const auto chunk = original.get_or_create_chunk({0, 0, 0});
    FillWater(*chunk, 4);
    chunk->water_edge_flux.clear();
    for (const auto& bytes : {P::SerializeWorldStreamingStateSnapshotJson(original),
                              P::SerializeChunkRecordPayloadJson(*chunk)}) {
        WorldStreamingState restored;
        std::vector<std::string> errors;
        ASSERT_TRUE(
            P::LoadWorldStreamingStateSnapshotJson(bytes, restored, errors, {.strict_water = true}))
            << (errors.empty() ? "" : errors.front());
        const auto actual = restored.find_chunk({0, 0, 0});
        ASSERT_NE(actual, nullptr);
        EXPECT_TRUE(actual->same_water_state(*chunk));
        EXPECT_TRUE(actual->water_edge_flux.empty());
    }
}

TEST(RegionalWaterPersistence, StrictWaterRequiresCompletePopulatedActiveGrid) {
    namespace P = Luminumbra::Persistence;
    for (const int resolution : {2, 4, 8, 16, 32}) {
        const auto cells =
            static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
        for (const auto count : {cells - 1u, cells, cells + 1u}) {
            for (const bool active : {false, true}) {
                for (const bool empty_flux : {false, true}) {
                    SCOPED_TRACE(resolution);
                    SCOPED_TRACE(count);
                    SCOPED_TRACE(active);
                    SCOPED_TRACE(empty_flux);
                    WorldStreamingState original;
                    const auto chunk = original.get_or_create_chunk({0, 0, 0});
                    FillWater(*chunk, resolution);
                    chunk->has_water_sim.store(active);
                    chunk->water_depth_mm.assign(count, 123);
                    chunk->water_bed_mm.assign(count, -100);
                    chunk->water_edge_flux.assign(empty_flux ? 0u : 2u * count, -10);
                    chunk->mark_water_data_dirty();
                    const bool expected = count <= 1024u && (!active || count == cells);
                    for (const auto& bytes : {P::SerializeWorldStreamingStateSnapshotJson(original),
                                              P::SerializeChunkAuthoritySnapshotJson(*chunk),
                                              P::SerializeChunkRecordPayloadJson(*chunk)}) {
                        bool observed = !expected;
                        WorldStreamingState restored;
                        std::vector<std::string> errors;
                        ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
                            bytes, restored, errors, {.strict_water_valid = &observed}));
                        EXPECT_EQ(observed, expected);
                        EXPECT_EQ(P::LoadWorldStreamingStateSnapshotJson(
                                      bytes,
                                      restored,
                                      errors,
                                      {.strict_water = true, .strict_water_valid = &observed}),
                                  expected);
                        EXPECT_EQ(observed, expected);
                        if (expected) {
                            ASSERT_NE(restored.find_chunk({0, 0, 0}), nullptr);
                            EXPECT_TRUE(restored.find_chunk({0, 0, 0})->same_water_state(*chunk));
                            EXPECT_TRUE(errors.empty());
                        } else {
                            EXPECT_TRUE(restored.empty());
                            ASSERT_FALSE(errors.empty());
                            EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
                        }
                    }
                }
            }
        }
    }
}

TEST(RegionalWaterPersistence, StrictWaterRequiresExactSizesForEachPopulatedActiveArray) {
    namespace P = Luminumbra::Persistence;
    for (const int resolution : {2, 4, 8, 16, 32}) {
        WorldStreamingState original;
        const auto chunk = original.get_or_create_chunk({0, 0, 0});
        const auto cells =
            static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
        for (const char* field : {"water_depth_mm", "water_bed_mm", "water_edge_flux"}) {
            const std::string_view name(field);
            const auto required = name == "water_edge_flux" ? 2u * cells : cells;
            for (const auto count : {required - 1u, required, required + 1u}) {
                SCOPED_TRACE(resolution);
                SCOPED_TRACE(field);
                SCOPED_TRACE(count);
                FillWater(*chunk, resolution);
                auto& grid = name == "water_depth_mm" ? chunk->water_depth_mm
                             : name == "water_bed_mm" ? chunk->water_bed_mm
                                                      : chunk->water_edge_flux;
                grid.assign(count, 0);
                for (const auto& bytes : {P::SerializeWorldStreamingStateSnapshotJson(original),
                                          P::SerializeChunkRecordPayloadJson(*chunk)}) {
                    WorldStreamingState restored;
                    std::vector<std::string> errors;
                    EXPECT_EQ(P::LoadWorldStreamingStateSnapshotJson(
                                  bytes, restored, errors, {.strict_water = true}),
                              count == required);
                    if (count == required) {
                        EXPECT_EQ(restored.size(), 1u);
                        EXPECT_TRUE(errors.empty());
                    } else {
                        EXPECT_TRUE(restored.empty());
                        ASSERT_FALSE(errors.empty());
                        EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
                    }
                }
            }
        }
    }
}

TEST(RegionalWaterPersistence, StrictEncodedWaterRefusesMalformedIntegersAndEnvelopes) {
    namespace P = Luminumbra::Persistence;
    Chunk chunk({0, 0, 0});
    FillWater(chunk, 4);
    auto snapshot = nlohmann::json::parse(P::SerializeChunkRecordPayloadJson(chunk));
    snapshot["chunks"].push_back(snapshot["chunks"][0]);
    snapshot["chunks"][1]["coords"] = {{"x", 1}, {"y", 0}, {"z", 0}};
    snapshot["chunks"][1]["chunk_id"] = Chunk::calculate_id({1, 0, 0});
    snapshot["chunk_count"] = 2;
    for (const char* field : {"water_depth_mm", "water_bed_mm", "water_edge_flux"}) {
        for (int fault = 0; fault < 17; ++fault) {
            SCOPED_TRACE(field);
            SCOPED_TRACE(fault);
            auto malformed = snapshot;
            auto& water = malformed["chunks"][1];
            auto& array = water[field];
            if (fault == 0) {
                water.erase(field);
            } else if (fault == 1) {
                array = nullptr;
            } else if (fault == 2) {
                array = nlohmann::json::array();
            } else if (fault == 3) {
                array.erase("count");
            } else if (fault == 4) {
                array["count"] = -1;
            } else if (fault == 5) {
                array["count"] = 1.5;
            } else if (fault == 6) {
                array["count"] = std::numeric_limits<std::uint64_t>::max();
            } else if (fault == 7) {
                array["count"] = 1025u;
            } else if (fault == 8) {
                array["type"] = "u32";
            } else if (fault == 9) {
                array["type"] = "i64";
            } else if (fault == 10) {
                array["enc"] = "unknown";
            } else if (fault == 11) {
                array["data"] = false;
            } else if (fault == 12) {
                array["data"] = "!" + array["data"].get<std::string>().substr(1);
            } else if (fault == 13) {
                array["data"] = array["data"].get<std::string>().substr(1);
            } else if (fault == 14) {
                array.erase("data");
            } else if (fault == 15) {
                array["extra"] = 0;
            } else {
                array["count"] = 0u;
            }
            WorldStreamingState restored;
            restored.get_or_create_chunk({2, 0, 0});
            std::vector<std::string> errors;
            bool valid = true;
            EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
                malformed.dump(),
                restored,
                errors,
                {.strict_water = true, .strict_water_valid = &valid}));
            EXPECT_FALSE(valid);
            EXPECT_TRUE(restored.empty());
            ASSERT_FALSE(errors.empty());
            EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
        }
    }
    for (const auto depth : {-1, std::numeric_limits<std::int32_t>::min()}) {
        FillWater(chunk, 4, depth);
        auto malformed = snapshot;
        malformed["chunks"][1]["water_depth_mm"] = nlohmann::json::parse(
            P::SerializeChunkRecordPayloadJson(chunk))["chunks"][0]["water_depth_mm"];
        WorldStreamingState restored;
        std::vector<std::string> errors;
        bool valid = true;
        ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
            malformed.dump(), restored, errors, {.strict_water_valid = &valid}));
        EXPECT_FALSE(valid);
        EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
            malformed.dump(), restored, errors, {.strict_water = true}));
        EXPECT_TRUE(restored.empty());
        ASSERT_FALSE(errors.empty());
        EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
    }
}

TEST(RegionalWaterPersistence, StrictEncodedWaterChecksMirrorCountsBeforeDecodingArrays) {
    namespace P = Luminumbra::Persistence;
    Chunk chunk({0, 0, 0});
    FillWater(chunk, 4);
    const auto snapshot = nlohmann::json::parse(P::SerializeChunkRecordPayloadJson(chunk));
    for (const char* field : {"water_level_data", "water_flow_data", "water_sim_terrain_height"}) {
        for (const std::size_t count : {0u, 1u, 1024u}) {
            SCOPED_TRACE(field);
            SCOPED_TRACE(count);
            chunk.water_level_data.assign(count, 0.1f);
            chunk.water_flow_data.assign(count, Vec2(0.1f));
            chunk.water_sim_terrain_height.assign(count, -0.1f);
            bool valid = false;
            const auto bytes = P::SerializeChunkRecordPayloadJson(chunk, &valid);
            EXPECT_TRUE(valid);
            WorldStreamingState restored;
            std::vector<std::string> errors;
            ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
                bytes, restored, errors, {.strict_water = true, .strict_water_valid = &valid}))
                << (errors.empty() ? "" : errors.front());
            EXPECT_TRUE(valid);
            ASSERT_NE(restored.find_chunk({0, 0, 0}), nullptr);
            EXPECT_TRUE(restored.find_chunk({0, 0, 0})->same_water_state(chunk));
        }
        for (int fault = 0; fault < 9; ++fault) {
            SCOPED_TRACE(field);
            SCOPED_TRACE(fault);
            auto malformed = snapshot;
            auto& array = malformed["chunks"][0][field];
            if (fault == 0) {
                array["count"] = 1025u;
            } else if (fault == 1) {
                array["count"] = std::numeric_limits<std::uint64_t>::max();
            } else if (fault == 2) {
                array["count"] = -1;
            } else if (fault == 3) {
                array["count"] = 1.5;
            } else if (fault == 4) {
                array["count"] = "1025";
            } else if (fault == 5) {
                array["count"] = nullptr;
            } else if (fault == 6) {
                array.erase("count");
            } else if (fault == 7) {
                array = nullptr;
            } else {
                malformed["chunks"][0].erase(field);
            }
            // The earlier SDF array must never be decoded before water counts are checked.
            malformed["chunks"][0]["sdf_data"] = nullptr;
            WorldStreamingState restored;
            restored.get_or_create_chunk({1, 0, 0});
            std::vector<std::string> errors;
            bool valid = true;
            EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
                malformed.dump(),
                restored,
                errors,
                {.strict_water = true, .strict_water_valid = &valid}));
            EXPECT_FALSE(valid);
            EXPECT_TRUE(restored.empty());
            ASSERT_FALSE(errors.empty());
            EXPECT_NE(errors.front().find(fault < 6 ? "Saved water grid shape refused"
                                                    : "Saved water structure refused"),
                      std::string::npos);
        }
    }
}

TEST(RegionalWaterPersistence, StrictEncodedWaterRefusesInvalidResolutionAndState) {
    namespace P = Luminumbra::Persistence;
    Chunk chunk({0, 0, 0});
    FillWater(chunk, 4);
    const auto snapshot = nlohmann::json::parse(P::SerializeChunkRecordPayloadJson(chunk));
    const std::vector<std::pair<std::string, nlohmann::json>> changes{
        {"/water_state", nullptr},
        {"/water_state/has_water_sim", "true"},
        {"/water_state/current_water_resolution", -1},
        {"/water_state/current_water_resolution", 1},
        {"/water_state/current_water_resolution", 3},
        {"/water_state/current_water_resolution", 33},
        {"/water_state/current_water_resolution", std::numeric_limits<std::uint64_t>::max()},
        {"/water_state/current_water_resolution", 4.5},
        {"/water_state/current_water_resolution", "4"}};
    for (const auto& [pointer, replacement] : changes) {
        SCOPED_TRACE(pointer);
        SCOPED_TRACE(replacement.dump());
        auto malformed = snapshot;
        malformed["chunks"][0][nlohmann::json::json_pointer(pointer)] = replacement;
        WorldStreamingState restored;
        restored.get_or_create_chunk({1, 0, 0});
        std::vector<std::string> errors;
        bool valid = true;
        EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
            malformed.dump(),
            restored,
            errors,
            {.strict_water = true, .strict_water_valid = &valid}));
        EXPECT_FALSE(valid);
        EXPECT_TRUE(restored.empty());
        ASSERT_FALSE(errors.empty());
        EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
    }
}

TEST(RegionalWaterPersistence, StrictEncodedWaterPreservesIntegerRangeEndpoints) {
    namespace P = Luminumbra::Persistence;
    Chunk chunk({0, 0, 0});
    FillWater(chunk, 2);
    constexpr auto minimum = std::numeric_limits<std::int32_t>::min();
    constexpr auto maximum = std::numeric_limits<std::int32_t>::max();
    chunk.water_depth_mm = {0, maximum, 0, maximum};
    chunk.water_bed_mm = {minimum, maximum, minimum, maximum};
    chunk.water_edge_flux = {
        minimum, maximum, minimum, maximum, minimum, maximum, minimum, maximum};
    WorldStreamingState restored;
    std::vector<std::string> errors;
    bool valid = false;
    ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
        P::SerializeChunkRecordPayloadJson(chunk),
        restored,
        errors,
        {.strict_water = true, .strict_water_valid = &valid}));
    EXPECT_TRUE(valid);
    ASSERT_NE(restored.find_chunk({0, 0, 0}), nullptr);
    EXPECT_TRUE(restored.find_chunk({0, 0, 0})->same_water_state(chunk));
}

TEST(RegionalWaterPersistence, StrictWaterReportsMalformedStructuresBeforeInsertion) {
    namespace P = Luminumbra::Persistence;
    WorldStreamingState original;
    const auto chunk = original.get_or_create_chunk({0, 0, 0});
    FillWater(*chunk, 4);
    for (const auto& bytes : {P::SerializeWorldStreamingStateSnapshotJson(original),
                              P::SerializeChunkAuthoritySnapshotJson(*chunk)}) {
        const auto snapshot = nlohmann::json::parse(bytes);
        for (const char* field : {"water_state",
                                  "water_depth_mm",
                                  "water_bed_mm",
                                  "water_edge_flux",
                                  "water_level_data",
                                  "water_flow_data",
                                  "water_sim_terrain_height"}) {
            for (const auto& invalid : {nlohmann::json(nullptr),
                                        nlohmann::json(false),
                                        nlohmann::json(1),
                                        nlohmann::json(1.5),
                                        nlohmann::json("invalid"),
                                        nlohmann::json::array(),
                                        nlohmann::json::object()}) {
                // Empty flux and render mirrors are legal, independent writer shapes.
                const std::string_view name(field);
                if (invalid.is_array() && invalid.empty() &&
                    (name == "water_edge_flux" || name == "water_level_data" ||
                     name == "water_flow_data" || name == "water_sim_terrain_height"))
                    continue;
                SCOPED_TRACE(field);
                SCOPED_TRACE(invalid.dump());
                auto malformed = snapshot;
                malformed["chunks"][0][field] = invalid;
                WorldStreamingState restored;
                restored.get_or_create_chunk({1, 0, 0});
                std::vector<std::string> errors;
                bool valid = true;
                EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
                    malformed.dump(),
                    restored,
                    errors,
                    {.strict_water = true, .strict_water_valid = &valid}));
                EXPECT_FALSE(valid);
                EXPECT_TRUE(restored.empty());
                ASSERT_FALSE(errors.empty());
                EXPECT_NE(errors.front().find("Saved water"), std::string::npos);
            }
        }
    }
}

TEST(RegionalWaterPersistence, StrictWaterRefusesPartialRetainedPairsRegardlessOfActivity) {
    namespace P = Luminumbra::Persistence;
    for (const bool active : {false, true}) {
        for (const int resolution : {0, 4, 8}) {
            for (const bool partial_flux : {false, true}) {
                SCOPED_TRACE(active);
                SCOPED_TRACE(resolution);
                SCOPED_TRACE(partial_flux);
                WorldStreamingState original;
                const auto chunk = original.get_or_create_chunk({0, 0, 0});
                FillWater(*chunk, 4);
                chunk->has_water_sim.store(active);
                chunk->current_water_resolution.store(resolution);
                chunk->water_depth_mm.pop_back();
                if (partial_flux) {
                    chunk->water_bed_mm.clear();
                    chunk->water_edge_flux = {2, 3, 4};
                }
                for (const auto& bytes : {P::SerializeWorldStreamingStateSnapshotJson(original),
                                          P::SerializeChunkRecordPayloadJson(*chunk)}) {
                    WorldStreamingState restored;
                    std::vector<std::string> errors;
                    EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(
                        bytes, restored, errors, {.strict_water = true}));
                    EXPECT_TRUE(restored.empty());
                    EXPECT_FALSE(errors.empty());
                }
            }
        }
    }
}

namespace Planning = Luminumbra::Systems::RegionalWater;
using Luminumbra::world::ActiveRegionLedger;
using Luminumbra::world::RegionKey;
using Luminumbra::world::RegionSchedule;
using Luminumbra::world::RegionState;
using Luminumbra::world::WorldClock;

Planning::Resident ResidentAt(int x, int z = 0, int y = 0) {
    return {.id = Chunk::calculate_id({x, y, z})};
}

Planning::SourceInput SourceAt(std::uint64_t id, const Vec3& position, float rate = 1.0f) {
    return {.id = id, .position = position, .physical = {.flow_rate = rate}};
}

ActiveRegionLedger PlanningLedger(std::initializer_list<RegionKey> owners,
                                  world::RegionSchedulerConfig config = {}) {
    ActiveRegionLedger ledger(config);
    for (const auto owner : owners) {
        ledger.mark_edited(owner, WorldClock{});
    }
    return ledger;
}

constexpr std::uint64_t kPlanningCapacity = 2 * 64 + 4 * 8;

void ExpectInteriorCreditConserved(const ActiveRegionLedger& ledger, const Planning::Plan& plan) {
    const auto old_debt =
        std::accumulate(ledger.water_debts().begin(),
                        ledger.water_debts().end(),
                        std::uint64_t{0},
                        [](std::uint64_t sum, const auto& debt) { return sum + debt.second; });
    const auto new_debt =
        std::accumulate(plan.regions.begin(),
                        plan.regions.end(),
                        std::uint64_t{0},
                        [](std::uint64_t sum, const auto& region) { return sum + region.debt; });
    const auto demand =
        std::accumulate(plan.regions.begin(),
                        plan.regions.end(),
                        std::uint64_t{0},
                        [](auto sum, const auto& region) { return sum + region.candidates; });
    EXPECT_EQ(new_debt + plan.allocated_windows * world::water_share::kQ32,
              old_debt + std::min(plan.global_windows - plan.border_windows, demand) *
                             world::water_share::kQ32);
    EXPECT_EQ(plan.allocated_windows, plan.interiors.size());
}

TEST(RegionalWaterPlanning, EveryResidentSourceAndDuePermutationProducesTheSameCanonicalPlan) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    ledger.set_water_cursor({0, 0}, 1);
    std::vector<Planning::Resident> residents{
        ResidentAt(31), ResidentAt(32), ResidentAt(31, 1), ResidentAt(32, 1)};
    const std::vector<Planning::SourceInput> sources{
        SourceAt(1, {500, 0, 1}), SourceAt(2, {513, 0, 17}), SourceAt(3, {500, 0, 1}, 2.0f)};
    RegionSchedule schedule;
    schedule.due = {{1, 0}, {0, 0}};
    const Planning::Inputs inputs{.cell_budget = 10 * kPlanningCapacity};
    const auto expected = Planning::Build(residents, sources, ledger, schedule, inputs);
    ASSERT_EQ(expected.faces.size(), 4u);
    EXPECT_EQ(expected.border_windows, 4u);
    EXPECT_EQ(expected.participants.size(), 4u);
    EXPECT_EQ(expected.sources.size(), 3u);
    EXPECT_TRUE(std::is_sorted(expected.participants.begin(), expected.participants.end()));
    EXPECT_TRUE(std::is_sorted(expected.sources.begin(), expected.sources.end()));
    const auto encoded = ledger.encode();
    std::sort(residents.begin(), residents.end(), [](const auto& a, const auto& b) {
        return a.id < b.id;
    });
    do {
        auto permuted_sources = sources;
        do {
            EXPECT_EQ(Planning::Build(residents, permuted_sources, ledger, schedule, inputs),
                      expected);
            std::reverse(schedule.due.begin(), schedule.due.end());
            EXPECT_EQ(Planning::Build(residents, permuted_sources, ledger, schedule, inputs),
                      expected);
        } while (std::next_permutation(permuted_sources.begin(),
                                       permuted_sources.end(),
                                       [](const auto& a, const auto& b) { return a.id < b.id; }));
    } while (std::next_permutation(residents.begin(),
                                   residents.end(),
                                   [](const auto& a, const auto& b) { return a.id < b.id; }));
    EXPECT_EQ(ledger.encode(), encoded);
}

TEST(RegionalWaterPlanning, InteriorAndSeamCadenceExcludeUnavailableOwners) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}, {3, 0}});
    auto& records = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
    records.at({0, 0}).state = RegionState::Reduced;
    records.at({0, 0}).cadence_shift = 2;
    records.at({0, 0}).cadence_phase = 3;
    records.at({1, 0}).state = RegionState::Reduced;
    records.at({1, 0}).cadence_shift = 1;
    records.at({1, 0}).cadence_phase = 1;
    records.at({2, 0}).state = RegionState::Frozen;
    const std::vector<Planning::Resident> residents{
        ResidentAt(31), ResidentAt(32), ResidentAt(64), ResidentAt(128)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}, {1, 0}, {2, 0}, {4, 0}};
    Planning::Inputs inputs{.cell_budget = 4 * kPlanningCapacity};
    schedule.tick = 2;
    EXPECT_TRUE(Planning::Build(residents, {}, ledger, schedule, inputs).participants.empty());
    schedule.tick = 4;
    const auto off_phase = Planning::Build(residents, {}, ledger, schedule, inputs);
    EXPECT_TRUE(off_phase.faces.empty());
    EXPECT_TRUE(off_phase.interiors.empty());
    EXPECT_TRUE(off_phase.participants.empty());
    schedule.tick = 3;
    const auto due = Planning::Build(residents, {}, ledger, schedule, inputs);
    EXPECT_EQ(due.interiors, (std::vector<ChunkID>{residents[0].id, residents[1].id}));
    ASSERT_EQ(due.faces.size(), 1u);
    EXPECT_EQ(due.faces[0].common_shift, 2u);
    EXPECT_EQ(due.participants, due.interiors);
}

TEST(RegionalWaterPlanning, EveryFaceRequiresBothPersistedPhasesAndScheduleMembership) {
    struct Cadences {
        std::uint8_t left_shift, right_shift;
        std::uint32_t left_phase, right_phase;
    };
    for (const auto cadence : {Cadences{0, 0, 0, 0},
                               Cadences{1, 1, 1, 1},
                               Cadences{1, 1, 0, 1},
                               Cadences{2, 1, 3, 1},
                               Cadences{1, 2, 1, 2},
                               Cadences{16, 16, 65535, 65535}}) {
        auto ledger = PlanningLedger({{0, 0}, {1, 0}});
        auto& records =
            const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
        records.at({0, 0}).cadence_shift = cadence.left_shift;
        records.at({0, 0}).cadence_phase = cadence.left_phase;
        records.at({1, 0}).cadence_shift = cadence.right_shift;
        records.at({1, 0}).cadence_phase = cadence.right_phase;
        const auto before = ledger.encode();
        const std::vector residents{ResidentAt(30), ResidentAt(31), ResidentAt(32), ResidentAt(33)};
        for (const std::uint64_t tick : {std::uint64_t{0},
                                         std::uint64_t{1},
                                         std::uint64_t{2},
                                         std::uint64_t{3},
                                         std::uint64_t{4},
                                         std::uint64_t{5},
                                         std::uint64_t{6},
                                         std::uint64_t{7},
                                         std::uint64_t{65535},
                                         WorldClock::kTickLimit - 1}) {
            for (unsigned int membership = 0; membership < 4; ++membership) {
                SCOPED_TRACE(::testing::Message()
                             << static_cast<unsigned int>(cadence.left_shift) << ','
                             << static_cast<unsigned int>(cadence.right_shift) << ','
                             << cadence.left_phase << ',' << cadence.right_phase << ',' << tick
                             << ',' << membership);
                RegionSchedule schedule;
                schedule.tick = tick;
                if ((membership & 1u) != 0) {
                    schedule.due.push_back({0, 0});
                }
                if ((membership & 2u) != 0) {
                    schedule.due.push_back({1, 0});
                }
                const bool left_due =
                    (membership & 1u) != 0 &&
                    tick % (std::uint64_t{1} << cadence.left_shift) == cadence.left_phase;
                const bool right_due =
                    (membership & 2u) != 0 &&
                    tick % (std::uint64_t{1} << cadence.right_shift) == cadence.right_phase;
                const auto plan = Planning::Build(
                    residents, {}, ledger, schedule, {.cell_budget = 10 * kPlanningCapacity});
                const auto owner_count =
                    static_cast<std::size_t>(left_due) + static_cast<std::size_t>(right_due);
                EXPECT_EQ(plan.interiors.size(), 2 * owner_count);
                EXPECT_EQ(plan.regions.size(), owner_count);
                EXPECT_EQ(plan.faces.size(), owner_count + (left_due && right_due ? 1u : 0u));
                EXPECT_EQ(plan.border_windows, left_due && right_due ? 2u : 0u);
                EXPECT_EQ(plan.allocated_windows, plan.interiors.size());
                EXPECT_EQ(plan.participants, plan.interiors);
                for (const auto& face : plan.faces) {
                    EXPECT_TRUE(face.owner.x == 0 ? left_due : right_due);
                    EXPECT_TRUE(face.neighbor.x == 0 ? left_due : right_due);
                }
                EXPECT_LE(plan.total_cells, 10 * kPlanningCapacity);
                EXPECT_EQ(ledger.encode(), before);
            }
        }
    }
}

TEST(RegionalWaterPlanning, ThreeWindowsServeEveryEligibleSeamWithinItsFaceCountTicks) {
    for (const int seam_count : {1, 2, 3, 5}) {
        for (const bool is_x : {false, true}) {
            auto ledger = PlanningLedger({});
            RegionSchedule schedule;
            std::vector<Planning::Resident> residents;
            for (int seam = 0; seam < seam_count; ++seam) {
                for (const int coordinate : {64 * seam + 31, 64 * seam + 32}) {
                    const RegionKey owner =
                        is_x ? RegionKey{coordinate / 32, 0} : RegionKey{0, coordinate / 32};
                    ledger.mark_edited(owner, WorldClock{});
                    schedule.due.push_back(owner);
                    residents.push_back(is_x ? ResidentAt(coordinate) : ResidentAt(0, coordinate));
                }
            }
            const auto count = static_cast<std::uint64_t>(seam_count);
            for (const std::uint64_t windows : {0u, 1u, 2u, 3u, 4u, 5u, 12u}) {
                std::vector<Planning::Face> served;
                std::uint64_t selected_interiors = 0;
                const auto funded = std::min(count, windows == 0 ? 0 : (windows - 1) / 2);
                for (std::uint64_t step = 0; step < 3 * count; ++step) {
                    // Start near the tick limit to cover a large non-zero rotation offset.
                    schedule.tick = WorldClock::kTickLimit - 3 * count + step;
                    SCOPED_TRACE(::testing::Message() << seam_count << ',' << is_x << ',' << windows
                                                      << ',' << schedule.tick);
                    const Planning::Inputs inputs{.cell_budget = windows * kPlanningCapacity,
                                                  .raining = true};
                    const auto before = ledger.encode();
                    const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
                    EXPECT_EQ(plan.faces.size(), funded);
                    EXPECT_EQ(plan.border_windows, 2 * funded);
                    // The reserved interior budget credits owners fractionally;
                    // selections consume whole Q32 units only after they accrue.
                    ExpectInteriorCreditConserved(ledger, plan);
                    selected_interiors += plan.allocated_windows;
                    EXPECT_LE(plan.border_windows + plan.allocated_windows, windows);
                    EXPECT_LE(plan.total_cells, inputs.cell_budget);
                    EXPECT_EQ(plan.residents_visited, residents.size());
                    EXPECT_TRUE(std::is_sorted(plan.faces.begin(), plan.faces.end()));
                    for (const auto& face : plan.faces) {
                        EXPECT_NE(face.owner, face.neighbor);
                        EXPECT_EQ(face.is_x, is_x);
                        EXPECT_TRUE(std::binary_search(
                            plan.participants.begin(), plan.participants.end(), face.positive));
                        EXPECT_TRUE(std::binary_search(
                            plan.participants.begin(), plan.participants.end(), face.other));
                        served.push_back(face);
                    }
                    std::reverse(residents.begin(), residents.end());
                    std::reverse(schedule.due.begin(), schedule.due.end());
                    EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs), plan);
                    EXPECT_EQ(ledger.encode(), before);
                    auto debts = ledger.water_debts();
                    for (const auto& region : plan.regions) {
                        if (region.debt == 0) {
                            debts.erase(region.owner);
                        } else {
                            debts.insert_or_assign(region.owner, region.debt);
                        }
                        ledger.set_water_cursor(region.owner, region.next_cursor);
                    }
                    ASSERT_TRUE(ledger.set_water_debts(debts));
                    if ((step + 1) % count == 0) {
                        std::sort(served.begin(), served.end());
                        served.erase(std::unique(served.begin(), served.end()), served.end());
                        EXPECT_EQ(served.size(), funded == 0 ? 0 : count);
                        served.clear();
                    }
                }
                EXPECT_EQ(selected_interiors == 0, windows == 0);
            }
        }
    }
}

TEST(RegionalWaterPlanning, ReducedCadenceRotatesEverySeamAcrossServiceOpportunities) {
    for (const int seam_count : {2, 3, 5}) {
        for (const bool is_x : {false, true}) {
            for (const std::uint8_t shift : {std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{16}}) {
                const auto period = std::uint64_t{1} << shift;
                for (const auto phase : {std::uint64_t{0}, period - 1}) {
                    auto ledger = PlanningLedger({});
                    RegionSchedule schedule;
                    std::vector<Planning::Resident> residents;
                    for (int seam = 0; seam < seam_count; ++seam) {
                        for (const int coordinate : {64 * seam + 31, 64 * seam + 32}) {
                            const RegionKey owner = is_x ? RegionKey{coordinate / 32, 0}
                                                         : RegionKey{0, coordinate / 32};
                            ledger.mark_edited(owner, WorldClock{});
                            schedule.due.push_back(owner);
                            residents.push_back(is_x ? ResidentAt(coordinate)
                                                     : ResidentAt(0, coordinate));
                        }
                    }
                    auto& records = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(
                        ledger.records());
                    for (int seam = 0; seam < seam_count; ++seam) {
                        auto& record = records.at(schedule.due[static_cast<std::size_t>(2 * seam)]);
                        record.state = RegionState::Reduced;
                        record.cadence_shift = shift;
                        record.cadence_phase = static_cast<std::uint32_t>(phase);
                    }
                    const auto before = ledger.encode();
                    const auto count = static_cast<std::uint64_t>(seam_count);
                    for (const auto first :
                         {std::uint64_t{0}, (WorldClock::kTickLimit >> shift) - count}) {
                        std::vector<Planning::Face> served;
                        for (std::uint64_t opportunity = first; opportunity < first + count;
                             ++opportunity) {
                            schedule.tick = (opportunity << shift) + phase;
                            SCOPED_TRACE(::testing::Message()
                                         << seam_count << ',' << is_x << ','
                                         << static_cast<unsigned int>(shift) << ',' << phase << ','
                                         << schedule.tick);
                            const Planning::Inputs inputs{.cell_budget = 3 * kPlanningCapacity};
                            const auto plan =
                                Planning::Build(residents, {}, ledger, schedule, inputs);
                            ASSERT_EQ(plan.faces.size(), 1u);
                            EXPECT_EQ(plan.border_windows, 2u);
                            EXPECT_EQ(plan.faces[0].common_shift, shift);
                            EXPECT_LE(plan.total_cells, inputs.cell_budget);
                            served.push_back(plan.faces[0]);
                            std::reverse(residents.begin(), residents.end());
                            std::reverse(schedule.due.begin(), schedule.due.end());
                            EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs),
                                      plan);
                            schedule.tick ^= 1u;
                            EXPECT_TRUE(Planning::Build(residents, {}, ledger, schedule, inputs)
                                            .faces.empty());
                        }
                        std::sort(served.begin(), served.end());
                        served.erase(std::unique(served.begin(), served.end()), served.end());
                        EXPECT_EQ(served.size(), count);
                    }
                    EXPECT_EQ(ledger.encode(), before);
                }
            }
        }
    }
}

TEST(RegionalWaterPlanning, ReloadPreservesOddCadenceSeamRotation) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}, {3, 0}});
    auto& records = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
    for (const RegionKey owner : {RegionKey{0, 0}, RegionKey{2, 0}}) {
        auto& record = records.at(owner);
        record.state = RegionState::Reduced;
        record.cadence_shift = 1;
        record.cadence_phase = ActiveRegionLedger::phase(owner, 1);
        ASSERT_EQ(record.cadence_phase, 1u);
    }
    ActiveRegionLedger reloaded;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), reloaded, error)) << error;
    const std::vector residents{ResidentAt(31), ResidentAt(32), ResidentAt(95), ResidentAt(96)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}, {1, 0}, {2, 0}, {3, 0}};
    for (const auto first : {std::uint64_t{1}, WorldClock::kTickLimit - 3}) {
        std::vector<Planning::Face> served;
        for (const auto tick : {first, first + 2}) {
            schedule.tick = tick;
            const Planning::Inputs inputs{.cell_budget = 3 * kPlanningCapacity};
            const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
            EXPECT_EQ(Planning::Build(residents, {}, reloaded, schedule, inputs), plan);
            ASSERT_EQ(plan.faces.size(), 1u);
            served.push_back(plan.faces[0]);
        }
        EXPECT_NE(served[0], served[1]);
    }
}

TEST(RegionalWaterPlanning, IneligibleAndSameOwnerFacesDoNotConsumeBorderRotationSlots) {
    const auto baseline_ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}, {3, 0}});
    const std::vector baseline{ResidentAt(31), ResidentAt(32), ResidentAt(95), ResidentAt(96)};
    for (int fault = 0; fault < 8; ++fault) {
        SCOPED_TRACE(fault);
        auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}});
        auto& records =
            const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
        auto residents = baseline;
        residents.push_back(ResidentAt(fault == 0 ? 160 : 159));
        residents.push_back(ResidentAt(fault == 0 ? 161 : 160));
        RegionSchedule schedule;
        schedule.due = {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}};
        switch (fault) {
            case 0: // One reserved window cannot select both same-owner interiors.
                break;
            case 1:
                residents[4].initialized = false;
                break;
            case 2:
                residents[4].awake = residents[5].awake = false;
                break;
            case 3:
                schedule.due.pop_back();
                break;
            case 4:
                records.at({5, 0}).state = RegionState::Frozen;
                break;
            case 5:
                residents[4].initialized = false;
                residents[4].preparation_ready = false;
                break;
            case 6:
                residents[4].available = false;
                break;
            case 7:
                records.erase({5, 0});
                break;
        }
        for (std::uint64_t tick = 0; tick < 4; ++tick) {
            schedule.tick = tick;
            RegionSchedule baseline_schedule;
            baseline_schedule.tick = tick;
            baseline_schedule.due = {{0, 0}, {1, 0}, {2, 0}, {3, 0}};
            const Planning::Inputs inputs{.cell_budget = 3 * kPlanningCapacity};
            const auto expected =
                Planning::Build(baseline, {}, baseline_ledger, baseline_schedule, inputs);
            const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
            EXPECT_EQ(plan.faces, expected.faces);
            EXPECT_EQ(plan.border_windows, 2u);
            EXPECT_EQ(plan.allocated_windows, 0u);
            const auto credited = std::accumulate(
                plan.regions.begin(),
                plan.regions.end(),
                std::uint64_t{0},
                [](std::uint64_t sum, const auto& region) { return sum + region.debt; });
            EXPECT_EQ(credited, world::water_share::kQ32);
            EXPECT_LE(plan.total_cells, inputs.cell_budget);
        }
    }
}

TEST(RegionalWaterPlanning, PreparationAdmissionRefusesTheOwnerWithoutSpendingItsBudget) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, world::water_share::kQ32}}));
    std::vector<Planning::Resident> residents{ResidentAt(0), ResidentAt(1), ResidentAt(32)};
    residents[0].initialized = false;
    residents[0].preparation_ready = false;
    RegionSchedule schedule;
    schedule.due = {{0, 0}, {1, 0}};
    const Planning::Inputs inputs{.cell_budget = kPlanningCapacity};
    const auto refused = Planning::Build(residents, {}, ledger, schedule, inputs);
    EXPECT_EQ(refused.interiors, (std::vector<ChunkID>{residents[2].id}));
    EXPECT_EQ(refused.refused_preparation, (std::vector<RegionKey>{{0, 0}}));
    ASSERT_EQ(refused.regions.size(), 1u);
    EXPECT_EQ(refused.regions[0].owner, (RegionKey{1, 0}));
    residents[0].preparation_ready = true;
    const auto admitted = Planning::Build(residents, {}, ledger, schedule, inputs);
    EXPECT_TRUE(admitted.refused_preparation.empty());
    EXPECT_EQ(admitted.interiors, (std::vector<ChunkID>{residents[0].id}));
    EXPECT_EQ(admitted.preparation_cells, 64u);
    residents[0].initialized = true;
    residents[0].resolution = 4;
    residents[0].preparation_ready = false;
    EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs), refused);
}

TEST(RegionalWaterPlanning, FixedBudgetAndSavedCursorsServeEveryOwnerAndHighestChunkId) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}});
    const std::vector<Planning::Resident> residents{
        ResidentAt(0), ResidentAt(2), ResidentAt(4), ResidentAt(32), ResidentAt(64)};
    RegionSchedule schedule;
    schedule.due = {{2, 0}, {1, 0}, {0, 0}};
    std::map<ChunkID, unsigned int> visits;
    for (std::uint64_t tick = 0; tick < 60; ++tick) {
        schedule.tick = tick;
        const Planning::Inputs inputs{.cell_budget = kPlanningCapacity};
        const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
        EXPECT_LE(plan.total_cells, inputs.cell_budget);
        EXPECT_LE(plan.allocated_windows + plan.border_windows, plan.global_windows);
        for (const auto id : plan.interiors) {
            ++visits[id];
        }
        auto debts = ledger.water_debts();
        for (const auto& region : plan.regions) {
            if (region.debt == 0) {
                debts.erase(region.owner);
            } else {
                debts.insert_or_assign(region.owner, region.debt);
            }
            ledger.set_water_cursor(region.owner, region.next_cursor);
        }
        ASSERT_TRUE(ledger.set_water_debts(debts));
    }
    for (const auto& resident : residents) {
        EXPECT_GT(visits[resident.id], 0u);
    }
    for (std::uint64_t budget = 0; budget < 8 * kPlanningCapacity; ++budget) {
        const auto plan = Planning::Build(residents, {}, ledger, schedule, {.cell_budget = budget});
        EXPECT_LE(plan.total_cells, budget);
        EXPECT_LE(plan.allocated_windows + plan.border_windows, plan.global_windows);
    }
}

TEST(RegionalWaterPlanning, SameOwnerGridServesEveryFaceWithinTwiceItsFaceCountThroughReload) {
    constexpr std::uint64_t face_count = 10, plan_bound = 2 * face_count;
    for (const std::uint64_t windows : {2u, 4u}) {
        for (const std::uint8_t shift : {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{16}}) {
            for (const auto first :
                 {std::uint64_t{0}, (WorldClock::kTickLimit >> shift) - plan_bound}) {
                auto ledger =
                    PlanningLedger({{0, 0}}, {.reduced_shift = std::max(std::uint8_t{1}, shift)});
                auto& record =
                    const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records())
                        .at({0, 0});
                record.state = shift == 0 ? RegionState::Active : RegionState::Reduced;
                record.cadence_shift = shift;
                record.cadence_phase = ActiveRegionLedger::phase({0, 0}, shift);
                const auto phase = record.cadence_phase;
                ledger.set_water_cursor({0, 0}, std::numeric_limits<std::uint64_t>::max());
                ActiveRegionLedger initial_reload;
                std::string initial_error;
                ASSERT_TRUE(
                    ActiveRegionLedger::decode(ledger.encode(), initial_reload, initial_error))
                    << initial_error;
                std::vector<Planning::Resident> residents;
                for (int z = 0; z < 2; ++z) {
                    for (int x = 0; x < 4; ++x) {
                        residents.push_back(ResidentAt(x, z));
                    }
                }
                std::vector<Planning::Face> served;
                RegionSchedule schedule;
                schedule.due = {{0, 0}};
                const Planning::Inputs inputs{.cell_budget = windows * kPlanningCapacity};
                for (std::uint64_t step = 0; step < plan_bound; ++step) {
                    schedule.tick = ((first + step) << shift) + phase;
                    SCOPED_TRACE(::testing::Message()
                                 << windows << ',' << static_cast<unsigned int>(shift) << ','
                                 << schedule.tick);
                    const auto before = ledger.encode();
                    const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
                    EXPECT_EQ(plan.border_windows, 0u);
                    EXPECT_EQ(plan.interiors.size(), windows);
                    EXPECT_LE(plan.total_cells, inputs.cell_budget);
                    ExpectInteriorCreditConserved(ledger, plan);
                    for (const auto& face : plan.faces) {
                        EXPECT_EQ(face.owner, face.neighbor);
                        EXPECT_TRUE(std::binary_search(
                            plan.interiors.begin(), plan.interiors.end(), face.positive));
                        EXPECT_TRUE(std::binary_search(
                            plan.interiors.begin(), plan.interiors.end(), face.other));
                        served.push_back(face);
                    }
                    std::reverse(residents.begin(), residents.end());
                    EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs), plan);
                    EXPECT_EQ(ledger.encode(), before);
                    ASSERT_EQ(plan.regions.size(), 1u);
                    ledger.set_water_cursor({0, 0}, plan.regions[0].next_cursor);
                    ActiveRegionLedger::WaterDebts debts;
                    if (plan.regions[0].debt != 0) {
                        debts.emplace(RegionKey{0, 0}, plan.regions[0].debt);
                    }
                    ASSERT_TRUE(ledger.set_water_debts(debts));
                    ActiveRegionLedger reloaded;
                    std::string error;
                    ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), reloaded, error))
                        << error;
                    EXPECT_EQ(Planning::Build(residents, {}, reloaded, schedule, inputs),
                              Planning::Build(residents, {}, ledger, schedule, inputs));
                    ledger = std::move(reloaded);
                }
                std::sort(served.begin(), served.end());
                served.erase(std::unique(served.begin(), served.end()), served.end());
                EXPECT_EQ(served.size(), face_count);
                EXPECT_EQ(std::count_if(served.begin(),
                                        served.end(),
                                        [](const auto& face) { return !face.is_x; }),
                          4);
            }
        }
    }
}

TEST(RegionalWaterPlanning, ActivePairCannotStarveOddPhaseReducedOwnerThroughReload) {
    constexpr auto unit = world::water_share::kQ32;
    constexpr unsigned int due_bound = 2;
    for (const auto saved :
         {std::uint64_t{0}, unit / 2, 4 * unit, world::water_share::kMaxDebt - unit}) {
        for (const auto first : {std::uint64_t{1}, WorldClock::kTickLimit - 5}) {
            auto ledger = PlanningLedger({{0, 0}, {1, 0}});
            auto& record =
                const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records())
                    .at({0, 0});
            record.state = RegionState::Reduced;
            record.cadence_shift = 1;
            record.cadence_phase = ActiveRegionLedger::phase({0, 0}, 1);
            ASSERT_EQ(record.cadence_phase, 1u);
            if (saved != 0) {
                ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, saved}}));
            }
            std::vector residents{ResidentAt(0), ResidentAt(34), ResidentAt(35)};
            const auto reduced_chunk = residents[0].id;
            RegionSchedule schedule;
            schedule.due = {{0, 0}, {1, 0}};
            unsigned int due_without_service = 0;
            for (std::uint64_t step = 0; step < 5; ++step) {
                schedule.tick = first + step;
                SCOPED_TRACE(::testing::Message() << saved << ',' << schedule.tick);
                const auto before = ledger.encode();
                const Planning::Inputs inputs{.cell_budget = 2 * kPlanningCapacity};
                const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
                EXPECT_EQ(plan.border_windows, 0u);
                EXPECT_LE(plan.allocated_windows, 2u);
                EXPECT_LE(plan.total_cells, inputs.cell_budget);
                const bool served =
                    std::binary_search(plan.interiors.begin(), plan.interiors.end(), reduced_chunk);
                if (step % 2 == 0) {
                    ASSERT_EQ(plan.regions.size(), 2u);
                    ExpectInteriorCreditConserved(ledger, plan);
                    due_without_service = served ? 0 : due_without_service + 1;
                    EXPECT_LT(due_without_service, due_bound);
                } else {
                    EXPECT_FALSE(served);
                    ASSERT_EQ(plan.regions.size(), 1u);
                    EXPECT_EQ(plan.regions[0].owner, (RegionKey{1, 0}));
                }
                std::reverse(residents.begin(), residents.end());
                std::reverse(schedule.due.begin(), schedule.due.end());
                EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs), plan);
                EXPECT_EQ(ledger.encode(), before);
                auto debts = ledger.water_debts();
                for (const auto& region : plan.regions) {
                    if (region.debt == 0) {
                        debts.erase(region.owner);
                    } else {
                        debts.insert_or_assign(region.owner, region.debt);
                    }
                    ledger.set_water_cursor(region.owner, region.next_cursor);
                }
                ASSERT_TRUE(ledger.set_water_debts(debts));
                ActiveRegionLedger reloaded;
                std::string error;
                ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), reloaded, error)) << error;
                EXPECT_EQ(Planning::Build(residents, {}, reloaded, schedule, inputs),
                          Planning::Build(residents, {}, ledger, schedule, inputs));
                ledger = std::move(reloaded);
            }
        }
    }
}

TEST(RegionalWaterPlanning, EveryGrantedOwnerRotatesPairsOnItsOwnCadence) {
    constexpr std::uint64_t face_count = 3, plan_bound = 2 * face_count;
    for (const auto first : {std::uint64_t{1}, WorldClock::kTickLimit - 11}) {
        auto ledger = PlanningLedger({{0, 0}, {1, 0}});
        auto& record = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records())
                           .at({0, 0});
        record.state = RegionState::Reduced;
        record.cadence_shift = 1;
        record.cadence_phase = ActiveRegionLedger::phase({0, 0}, 1);
        ASSERT_EQ(record.cadence_phase, 1u);
        std::vector residents{ResidentAt(0),
                              ResidentAt(1),
                              ResidentAt(2),
                              ResidentAt(3),
                              ResidentAt(34),
                              ResidentAt(35),
                              ResidentAt(36),
                              ResidentAt(37)};
        RegionSchedule schedule;
        schedule.due = {{0, 0}, {1, 0}};
        std::vector<Planning::Face> served;
        for (std::uint64_t step = 0; step < plan_bound; ++step) {
            schedule.tick = first + 2 * step;
            SCOPED_TRACE(schedule.tick);
            const Planning::Inputs inputs{.cell_budget = 4 * kPlanningCapacity};
            const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
            ASSERT_EQ(plan.regions.size(), 2u);
            EXPECT_EQ(plan.border_windows, 0u);
            EXPECT_EQ(plan.allocated_windows, 4u);
            EXPECT_LE(plan.total_cells, inputs.cell_budget);
            ExpectInteriorCreditConserved(ledger, plan);
            for (const auto& region : plan.regions) {
                EXPECT_EQ(region.windows, 2u);
                EXPECT_EQ(region.debt, 0u);
                ledger.set_water_cursor(region.owner, region.next_cursor);
            }
            for (const auto& face : plan.faces) {
                EXPECT_EQ(face.owner, face.neighbor);
                served.push_back(face);
            }
            std::reverse(residents.begin(), residents.end());
            ActiveRegionLedger reloaded;
            std::string error;
            ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), reloaded, error)) << error;
            ledger = std::move(reloaded);
        }
        std::sort(served.begin(), served.end());
        served.erase(std::unique(served.begin(), served.end()), served.end());
        EXPECT_EQ(served.size(), 2 * face_count);
    }
}

TEST(RegionalWaterPlanning, PairReservationsKeepIsolatedCandidatesAndFilterIneligibleEndpoints) {
    auto ledger = PlanningLedger({{0, 0}});
    std::vector residents{
        ResidentAt(0), ResidentAt(1), ResidentAt(4), ResidentAt(5), ResidentAt(8)};
    residents[2].awake = residents[3].awake = false;
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    std::map<ChunkID, unsigned int> visits;
    for (std::uint64_t tick = 0; tick < 12; ++tick) {
        schedule.tick = tick;
        const auto plan = Planning::Build(
            residents, {}, ledger, schedule, {.cell_budget = 2 * kPlanningCapacity});
        ExpectInteriorCreditConserved(ledger, plan);
        EXPECT_EQ(plan.interiors.size(), 2u);
        if (tick % 2 != 0) {
            ASSERT_EQ(plan.faces.size(), 1u);
            EXPECT_EQ(plan.faces[0].positive, residents[0].id);
            EXPECT_EQ(plan.faces[0].other, residents[1].id);
        }
        for (const auto id : plan.interiors) {
            ++visits[id];
        }
        ASSERT_EQ(plan.regions.size(), 1u);
        EXPECT_EQ(plan.regions[0].debt, 0u);
        ledger.set_water_cursor({0, 0}, plan.regions[0].next_cursor);
    }
    EXPECT_GT(visits[residents[0].id], 0u);
    EXPECT_GT(visits[residents[1].id], 0u);
    EXPECT_GT(visits[residents[4].id], 0u);
    EXPECT_EQ(visits[residents[2].id], 0u);
    EXPECT_EQ(visits[residents[3].id], 0u);

    schedule.tick = 1;
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, world::water_share::kMaxDebt}}));
    const auto before = ledger.encode();
    EXPECT_THROW(static_cast<void>(Planning::Build(
                     residents, {}, ledger, schedule, {.cell_budget = 2 * kPlanningCapacity})),
                 std::invalid_argument);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(RegionalWaterPlanning, ZeroCandidateOwnerCannotSpendSavedDebtAheadOfEligibleOwner) {
    constexpr auto saved = world::water_share::kMaxDebt;
    for (const bool sleeping : {false, true}) {
        auto ledger = PlanningLedger({{0, 0}, {1, 0}});
        ledger.set_water_cursor({0, 0}, std::numeric_limits<std::uint64_t>::max());
        ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, saved}}));
        RegionSchedule schedule;
        schedule.due = {{0, 0}, {1, 0}};
        std::vector residents{ResidentAt(34)};
        if (sleeping) {
            residents.push_back(ResidentAt(0));
            residents.back().awake = false;
        }
        const auto before = ledger.encode();
        const Planning::Inputs inputs{.cell_budget = kPlanningCapacity};
        const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
        EXPECT_EQ(plan.interiors, (std::vector<ChunkID>{residents[0].id}));
        EXPECT_EQ(plan.allocated_windows, 1u);
        ExpectInteriorCreditConserved(ledger, plan);
        ASSERT_EQ(plan.regions.size(), 2u);
        EXPECT_EQ(plan.regions[0].candidates, 0u);
        EXPECT_EQ(plan.regions[0].windows, 0u);
        EXPECT_EQ(plan.regions[0].debt, saved);
        EXPECT_EQ(plan.regions[0].next_cursor, std::numeric_limits<std::uint64_t>::max());
        EXPECT_EQ(plan.regions[1].debt, 0u);
        std::reverse(residents.begin(), residents.end());
        std::reverse(schedule.due.begin(), schedule.due.end());
        EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs), plan);
        EXPECT_EQ(ledger.encode(), before);
    }
}

TEST(RegionalWaterPlanning, FundedPairSpendsOwnerGrantAndRetainsUnselectedCredit) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    constexpr auto saved = world::water_share::kMaxDebt - 2 * world::water_share::kQ32;
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, saved}}));
    const std::vector residents{ResidentAt(0), ResidentAt(1), ResidentAt(34), ResidentAt(36)};
    RegionSchedule schedule;
    schedule.tick = 1;
    schedule.due = {{0, 0}, {1, 0}};
    const auto before = ledger.encode();
    const auto plan =
        Planning::Build(residents, {}, ledger, schedule, {.cell_budget = 3 * kPlanningCapacity});
    EXPECT_EQ(plan.border_windows, 0u);
    EXPECT_EQ(plan.allocated_windows, 2u);
    ASSERT_EQ(plan.faces.size(), 1u);
    ASSERT_EQ(plan.regions.size(), 2u);
    EXPECT_EQ(plan.regions[0].windows, 2u);
    EXPECT_EQ(plan.regions[0].debt, saved - world::water_share::kQ32 / 2);
    EXPECT_EQ(plan.regions[1].windows, 0u);
    EXPECT_EQ(plan.regions[1].debt, 3 * world::water_share::kQ32 / 2);
    ExpectInteriorCreditConserved(ledger, plan);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(RegionalWaterPlanning, SourceResolutionUsesResidentColumnsAndCanonicalQuantization) {
    auto ledger = PlanningLedger({{-1, -1}, {0, 0}});
    std::vector<Planning::Resident> residents{ResidentAt(-1, -1), ResidentAt(0, 0, 1)};
    residents[0].awake = residents[1].awake = false;
    RegionSchedule schedule;
    schedule.due = {{-1, -1}, {0, 0}};
    const std::vector<Planning::SourceInput> sources{
        SourceAt(1, {-0.5f, 32, -0.5f}), SourceAt(2, {1, 17, 1}), SourceAt(3, {1024, 0, 1})};
    const auto plan = Planning::Build(
        residents, sources, ledger, schedule, {.cell_budget = 2 * kPlanningCapacity});
    ASSERT_EQ(plan.sources.size(), 2u);
    EXPECT_EQ(plan.sources[0].target, residents[0].id);
    EXPECT_EQ(plan.sources[1].target, residents[1].id);
    EXPECT_EQ(plan.sources[0].cell, 63u);
    EXPECT_EQ(plan.sources[0].millimetres, 8);
    EXPECT_EQ(plan.interiors.size(), 2u);
    residents[1].initialized = false;
    const auto no_column = Planning::Build(
        residents, sources, ledger, schedule, {.cell_budget = 2 * kPlanningCapacity});
    EXPECT_EQ(no_column.sources.size(), 1u);
}

TEST(RegionalWaterPlanning, SourceCellsFloorWorldCoordinatesBeforeSubtractingChunkOrigins) {
    struct AxisCase {
        float position;
        int chunk, local_metres; // -1 denotes the cell immediately below zero.
    };
    constexpr AxisCase cases[] = {{-1e-16f, -1, -1},
                                  {-0.0f, 0, 0},
                                  {0.0f, 0, 0},
                                  {1e-16f, 0, 0},
                                  {-16.0f, -1, 0},
                                  {16.0f, 1, 0},
                                  {-16777216.0f, -1048576, 0},
                                  {16777215.0f, 1048575, 15}};
    for (const int resolution : {4, 8, 16, 32}) {
        for (const auto& x : cases) {
            for (const auto& z : cases) {
                SCOPED_TRACE(::testing::Message()
                             << resolution << ',' << x.position << ',' << z.position);
                const auto owner =
                    ActiveRegionLedger::region_at({static_cast<float>(x.chunk * CHUNK_SIZE_X),
                                                   0.0f,
                                                   static_cast<float>(z.chunk * CHUNK_SIZE_Z)});
                const auto ledger = PlanningLedger({owner});
                auto resident = ResidentAt(x.chunk, z.chunk);
                resident.resolution = resolution;
                resident.awake = false;
                const std::vector residents{resident};
                const std::vector sources{SourceAt(1, {x.position, 0.0f, z.position})};
                RegionSchedule schedule;
                schedule.due = {owner};
                const auto side = static_cast<std::uint64_t>(resolution);
                const auto plan = Planning::Build(
                    residents,
                    sources,
                    ledger,
                    schedule,
                    {.resolution = resolution, .cell_budget = 2 * side * side + 4 * side});
                ASSERT_EQ(plan.sources.size(), 1u);
                EXPECT_EQ(plan.sources[0].target, resident.id);
                const int cell_x = x.local_metres < 0 ? resolution - 1
                                                      : x.local_metres * resolution / CHUNK_SIZE_X;
                const int cell_z = z.local_metres < 0 ? resolution - 1
                                                      : z.local_metres * resolution / CHUNK_SIZE_Z;
                EXPECT_EQ(plan.sources[0].cell,
                          static_cast<std::size_t>(cell_z * resolution + cell_x));
                EXPECT_EQ(plan.interiors, (std::vector<ChunkID>{resident.id}));
            }
        }
    }
}

TEST(RegionalWaterPlanning, PriorAwakeFlagsWakeOnlyOneHopAndRainWakesSleepingResidents) {
    auto ledger = PlanningLedger({{0, 0}});
    std::vector<Planning::Resident> residents{ResidentAt(0), ResidentAt(1), ResidentAt(2)};
    residents[1].awake = residents[2].awake = false;
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    Planning::Inputs inputs{.cell_budget = 3 * kPlanningCapacity};
    const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
    EXPECT_EQ(plan.interiors, (std::vector<ChunkID>{residents[0].id, residents[1].id}));
    inputs.raining = true;
    EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs).interiors.size(), 3u);
    residents[0].available = false;
    inputs.raining = false;
    EXPECT_TRUE(Planning::Build(residents, {}, ledger, schedule, inputs).interiors.empty());
}

TEST(RegionalWaterPlanning, InvalidSourceRatesPositionsAndIdentitiesRefuseBeforeAllocation) {
    auto ledger = PlanningLedger({{0, 0}});
    std::vector<Planning::Resident> residents{ResidentAt(0)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    const Planning::Inputs inputs{.cell_budget = kPlanningCapacity};
    const auto before = ledger.encode();
    for (const float invalid : {-1.0f,
                                std::numeric_limits<float>::infinity(),
                                std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::max()}) {
        const std::vector sources{SourceAt(1, {10000, 0, 1}, invalid)};
        EXPECT_THROW(
            static_cast<void>(Planning::Build(residents, sources, ledger, schedule, inputs)),
            std::invalid_argument);
    }
    for (const Vec3 invalid : {Vec3(std::numeric_limits<float>::infinity()),
                               Vec3(0, std::numeric_limits<float>::quiet_NaN(), 0),
                               Vec3(16777216, 0, 0),
                               Vec3(0, 33554432, 0),
                               Vec3(0, std::numeric_limits<float>::max(), 0),
                               Vec3(0, -std::numeric_limits<float>::max(), 0)}) {
        const std::vector sources{SourceAt(1, invalid)};
        EXPECT_THROW(
            static_cast<void>(Planning::Build(residents, sources, ledger, schedule, inputs)),
            std::invalid_argument);
    }
    for (const float invalid : {std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::infinity(),
                                -std::numeric_limits<float>::infinity()}) {
        for (const Vec3 position :
             {Vec3(invalid, 0, 0), Vec3(0, invalid, 0), Vec3(0, 0, invalid)}) {
            const std::vector sources{SourceAt(1, position)};
            EXPECT_THROW(
                static_cast<void>(Planning::Build(residents, sources, ledger, schedule, inputs)),
                std::invalid_argument);
            EXPECT_THROW(static_cast<void>(Planning::Build({}, sources, ledger, schedule, inputs)),
                         std::invalid_argument);
        }
    }
    const std::vector duplicate_sources{SourceAt(1, {0, 0, 0}), SourceAt(1, {1, 0, 1})};
    EXPECT_THROW(
        static_cast<void>(Planning::Build(residents, duplicate_sources, ledger, schedule, inputs)),
        std::invalid_argument);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(RegionalWaterPlanning, InvalidCountsDuplicateResidentsAndConfigurationRefuseBeforeAllocation) {
    const auto ledger = PlanningLedger({{0, 0}});
    std::vector<Planning::Resident> residents{ResidentAt(0)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    const Planning::Inputs inputs{.cell_budget = kPlanningCapacity};
    const auto before = ledger.encode();
    residents.push_back(residents.front());
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    residents.resize(1);
    schedule.due.push_back({0, 0});
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    schedule.due.resize(1);
    EXPECT_THROW(
        static_cast<void>(Planning::Build(residents, {}, ledger, schedule, {.resolution = 3})),
        std::invalid_argument);
    residents[0].resolution = 3;
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    residents[0].resolution = 8;
    EXPECT_THROW(
        static_cast<void>(Planning::Build(
            residents,
            {},
            ledger,
            schedule,
            {.cell_budget = (world::water_share::kMaxWindowBudget + 1) * kPlanningCapacity})),
        std::invalid_argument);
    std::vector<Planning::Resident> oversized(Planning::kMaxResidents + 1);
    EXPECT_THROW(static_cast<void>(Planning::Build(oversized, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    std::vector<Planning::SourceInput> oversized_sources(Planning::kMaxSources + 1);
    EXPECT_THROW(
        static_cast<void>(Planning::Build(residents, oversized_sources, ledger, schedule, inputs)),
        std::invalid_argument);
    schedule.due.resize(static_cast<std::size_t>(ActiveRegionLedger::kMaxRegions) + 1);
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(RegionalWaterPlanning, PlanningLeavesWaterFixturesAndAbsentOwnerRegistersUnchanged) {
    Chunk chunk({0, 0, 0});
    FillWater(chunk, 8);
    auto ledger = PlanningLedger({{0, 0}, {4, 0}});
    for (std::int32_t x = 5; x < 133; ++x) {
        ledger.mark_edited({x, 0}, WorldClock{});
    }
    ASSERT_TRUE(ledger.set_water_debts({{{4, 0}, 19}}));
    const auto encoded = ledger.encode();
    const auto water_before = Snapshot(chunk);
    const std::vector residents{ResidentAt(0)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    const auto plan =
        Planning::Build(residents, {}, ledger, schedule, {.cell_budget = kPlanningCapacity});
    ASSERT_EQ(plan.regions.size(), 1u);
    EXPECT_EQ(plan.regions[0].owner, (RegionKey{0, 0}));
    EXPECT_EQ(Snapshot(chunk), water_before);
    EXPECT_EQ(ledger.encode(), encoded);
    const auto empty = Planning::Build({}, {}, ledger, schedule, {});
    EXPECT_TRUE(empty.participants.empty());
    EXPECT_EQ(empty.residents_visited, 0u);
    EXPECT_EQ(plan.residents_visited, residents.size());
}

TEST(RegionalWaterPlanning, EveryResolutionSealsUnfundedOrResizingBordersAndPaysForPreparation) {
    const auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    RegionSchedule schedule;
    schedule.due = {{0, 0}, {1, 0}};
    for (const int resolution : {4, 8, 16, 32}) {
        SCOPED_TRACE(resolution);
        std::vector<Planning::Resident> residents{ResidentAt(30), ResidentAt(31), ResidentAt(32)};
        for (auto& resident : residents) {
            resident.resolution = resolution;
        }
        const auto side = static_cast<std::uint64_t>(resolution);
        const auto capacity = 2 * side * side + 4 * side;
        for (std::uint64_t windows = 0; windows <= 6; ++windows) {
            const Planning::Inputs inputs{.resolution = resolution,
                                          .cell_budget = windows * capacity};
            const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
            EXPECT_LE(plan.total_cells, inputs.cell_budget);
            EXPECT_LE(plan.border_windows + plan.allocated_windows, windows);
            EXPECT_EQ(plan.border_windows, windows >= 3 ? 2u : 0u);
        }
        residents[1].initialized = false;
        residents[1].awake = false;
        residents[0].initialized = false;
        residents[0].awake = false;
        const auto prepared =
            Planning::Build(residents,
                            {},
                            ledger,
                            schedule,
                            {.resolution = resolution, .cell_budget = 6 * capacity});
        EXPECT_EQ(prepared.border_windows, 0u);
        EXPECT_EQ(prepared.preparation_cells, 2 * side * side);
        ASSERT_EQ(prepared.faces.size(), 1u); // Selected preparations still share an interior face.
        EXPECT_EQ(prepared.faces[0].owner, prepared.faces[0].neighbor);
        EXPECT_LE(prepared.total_cells, 6 * capacity);
    }
}

TEST(RegionalWaterPlanning, EmptyClaimsAndZeroBudgetPreserveCursorsAndServiceOnlyDueDebt) {
    auto ledger = PlanningLedger({{0, 0}});
    ledger.set_water_cursor({0, 0}, std::numeric_limits<std::uint64_t>::max());
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 2 * world::water_share::kQ32}}));
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    const std::vector residents{ResidentAt(0)};
    const auto zero = Planning::Build(residents, {}, ledger, schedule, {});
    ASSERT_EQ(zero.regions.size(), 1u);
    EXPECT_TRUE(zero.participants.empty());
    EXPECT_EQ(zero.regions[0].next_cursor, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(zero.regions[0].debt, 2 * world::water_share::kQ32);
    const auto empty =
        Planning::Build({}, {}, ledger, schedule, {.cell_budget = kPlanningCapacity});
    ASSERT_EQ(empty.regions.size(), 1u);
    EXPECT_EQ(empty.allocated_windows, 0u);
    EXPECT_EQ(empty.regions[0].windows, 0u);
    EXPECT_TRUE(empty.participants.empty());
    EXPECT_EQ(empty.regions[0].next_cursor, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(empty.regions[0].debt, 2 * world::water_share::kQ32);
    EXPECT_TRUE(Planning::Build(residents, {}, ledger, {}, {.cell_budget = kPlanningCapacity})
                    .interiors.empty());
}

TEST(RegionalWaterPlanning, DebtDrivenExcessGrantsRemainUnallocatedAndCarryUnservedDebt) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    constexpr auto unit = world::water_share::kQ32;
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 4 * unit}}));
    const auto before = ledger.encode();
    std::vector residents{ResidentAt(0), ResidentAt(32), ResidentAt(34), ResidentAt(36)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}, {1, 0}};
    const Planning::Inputs inputs{.cell_budget = 4 * kPlanningCapacity};
    const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
    ASSERT_EQ(plan.regions.size(), 2u);
    EXPECT_EQ(plan.regions[0].candidates, 1u);
    EXPECT_EQ(plan.regions[0].windows, 1u);
    EXPECT_EQ(plan.regions[0].debt, 4 * unit);
    EXPECT_EQ(plan.regions[1].windows, 0u);
    EXPECT_EQ(plan.regions[1].debt, 3 * unit);
    for (const auto& region : plan.regions) {
        const auto selected =
            std::count_if(plan.interiors.begin(), plan.interiors.end(), [&region](ChunkID id) {
                return Chunk::decode_id(id).x / 32 == region.owner.x;
            });
        EXPECT_EQ(region.windows, static_cast<std::uint64_t>(selected));
    }
    EXPECT_EQ(plan.allocated_windows, plan.interiors.size());
    EXPECT_EQ(plan.global_windows - plan.border_windows - plan.allocated_windows, 3u);
    EXPECT_EQ(plan.regions[0].debt + plan.regions[1].debt + plan.allocated_windows * unit,
              4 * unit + plan.global_windows * unit);
    std::reverse(residents.begin(), residents.end());
    std::reverse(schedule.due.begin(), schedule.due.end());
    EXPECT_EQ(Planning::Build(residents, {}, ledger, schedule, inputs), plan);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(RegionalWaterPlanning, MaximumUnusedCapacityNeverAccumulatesDebtAcrossPublishedPlans) {
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector residents{ResidentAt(0)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    const Planning::Inputs inputs{.cell_budget =
                                      world::water_share::kMaxWindowBudget * kPlanningCapacity};
    for (unsigned int call = 0; call < 4096; ++call) {
        SCOPED_TRACE(call);
        const auto before = ledger.encode();
        Planning::Plan plan;
        ASSERT_NO_THROW(plan = Planning::Build(residents, {}, ledger, schedule, inputs));
        EXPECT_EQ(ledger.encode(), before);
        ASSERT_EQ(plan.regions.size(), 1u);
        EXPECT_EQ(plan.interiors, (std::vector<ChunkID>{residents[0].id}));
        EXPECT_EQ(plan.global_windows, world::water_share::kMaxWindowBudget);
        EXPECT_EQ(plan.border_windows, 0u);
        EXPECT_EQ(plan.regions[0].debt, 0u);
        ExpectInteriorCreditConserved(ledger, plan);
        ledger.set_water_cursor(plan.regions[0].owner, plan.regions[0].next_cursor);
        ActiveRegionLedger::WaterDebts debts;
        if (plan.regions[0].debt != 0) {
            debts.emplace(plan.regions[0].owner, plan.regions[0].debt);
        }
        ASSERT_TRUE(ledger.set_water_debts(debts));
    }
}

TEST(RegionalWaterPlanning, StarvedCandidateCarriesSavedDebtUntilItsWindowIsFunded) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    const std::vector residents{ResidentAt(0), ResidentAt(34)};
    RegionSchedule schedule;
    schedule.due = {{0, 0}, {1, 0}};
    constexpr auto unit = world::water_share::kQ32;
    const Planning::Inputs inputs{.cell_budget = kPlanningCapacity};
    for (unsigned int call = 0; call < 3; ++call) {
        SCOPED_TRACE(call);
        const auto before = ledger.encode();
        const auto plan = Planning::Build(residents, {}, ledger, schedule, inputs);
        ASSERT_EQ(plan.regions.size(), 2u);
        ExpectInteriorCreditConserved(ledger, plan);
        EXPECT_EQ(plan.regions[0].debt, call == 1 ? 0 : unit / 2);
        EXPECT_EQ(plan.regions[1].debt, call == 1 ? unit : unit / 2);
        if (call == 0) {
            EXPECT_TRUE(plan.interiors.empty());
        } else {
            EXPECT_EQ(plan.interiors, (std::vector<ChunkID>{residents[call - 1].id}));
        }
        EXPECT_EQ(ledger.encode(), before);
        ActiveRegionLedger::WaterDebts debts;
        for (const auto& region : plan.regions) {
            if (region.debt != 0) {
                debts.emplace(region.owner, region.debt);
            }
            ledger.set_water_cursor(region.owner, region.next_cursor);
        }
        ASSERT_TRUE(ledger.set_water_debts(debts));
        const auto encoded = ledger.encode();
        ActiveRegionLedger reloaded;
        std::string error;
        ASSERT_TRUE(ActiveRegionLedger::decode(encoded, reloaded, error)) << error;
        ledger = std::move(reloaded);
    }
}

TEST(RegionalWaterPlanning, CandidateCapsPreserveFractionalAndMaximumDebtAcrossBudgets) {
    constexpr auto unit = world::water_share::kQ32;
    for (const std::uint64_t count : {0u, 1u, 3u}) {
        std::vector<Planning::Resident> residents;
        for (std::uint64_t index = 0; index < count; ++index) {
            residents.push_back(ResidentAt(static_cast<int>(2 * index)));
        }
        for (const std::uint64_t windows : {std::uint64_t{0},
                                            std::uint64_t{1},
                                            std::uint64_t{2},
                                            std::uint64_t{4},
                                            world::water_share::kMaxWindowBudget}) {
            const auto credit = std::min(count, windows) * unit;
            for (const auto saved :
                 {std::uint64_t{0}, unit / 2, 4 * unit, world::water_share::kMaxDebt - credit}) {
                SCOPED_TRACE(::testing::Message() << count << ',' << windows << ',' << saved);
                auto ledger = PlanningLedger({{0, 0}});
                if (saved != 0) {
                    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, saved}}));
                }
                ledger.set_water_cursor({0, 0}, std::numeric_limits<std::uint64_t>::max());
                const auto before = ledger.encode();
                RegionSchedule schedule;
                schedule.due = {{0, 0}};
                const auto plan = Planning::Build(
                    residents, {}, ledger, schedule, {.cell_budget = windows * kPlanningCapacity});
                ASSERT_EQ(plan.regions.size(), 1u);
                const auto selected = std::min(count, windows);
                EXPECT_EQ(plan.interiors.size(), selected);
                EXPECT_EQ(plan.regions[0].windows, selected);
                EXPECT_EQ(plan.allocated_windows, plan.interiors.size());
                EXPECT_EQ(plan.regions[0].debt, saved + credit - selected * unit);
                EXPECT_EQ(plan.global_windows - plan.border_windows - plan.allocated_windows,
                          windows - selected);
                if (selected == 0) {
                    EXPECT_EQ(plan.regions[0].next_cursor,
                              std::numeric_limits<std::uint64_t>::max());
                } else {
                    EXPECT_EQ(plan.regions[0].next_cursor,
                              (std::numeric_limits<std::uint64_t>::max() % count + selected) %
                                  count);
                }
                EXPECT_EQ(ledger.encode(), before);
            }
        }
    }
}

TEST(RegionalWaterPlanning, InvalidCadenceTickOwnersAndDebtOverflowRefuseWithoutMutation) {
    auto ledger = PlanningLedger({{0, 0}});
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    const std::vector residents{ResidentAt(0)};
    const Planning::Inputs inputs{.cell_budget = kPlanningCapacity};
    auto& record =
        const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records()).at({0, 0});
    record.cadence_shift = 17;
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    record.cadence_shift = 0;
    record.cadence_phase = 1;
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    record.cadence_phase = 0;
    record.state = static_cast<RegionState>(255);
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    record.state = RegionState::Active;
    schedule.tick = WorldClock::kTickLimit;
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    schedule.tick = 0;
    schedule.due = {{32768, 0}};
    EXPECT_THROW(static_cast<void>(Planning::Build({}, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    schedule.due = {{0, 0}};
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, world::water_share::kMaxDebt}}));
    const auto before = ledger.encode();
    EXPECT_THROW(static_cast<void>(Planning::Build(residents, {}, ledger, schedule, inputs)),
                 std::invalid_argument);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(RegionalWaterPlanning, WorldBoundariesNeverWrapFacesAndZeroSourcesDoNotWakeResidents) {
    auto ledger = PlanningLedger({{-32768, 0}, {32767, 0}});
    const std::vector residents{ResidentAt(-1048576), ResidentAt(1048575)};
    RegionSchedule schedule;
    schedule.due = {{-32768, 0}, {32767, 0}};
    const auto plan =
        Planning::Build(residents, {}, ledger, schedule, {.cell_budget = 4 * kPlanningCapacity});
    EXPECT_TRUE(plan.faces.empty());
    EXPECT_EQ(plan.interiors.size(), 2u);
    auto sleeping = residents;
    for (auto& resident : sleeping) {
        resident.awake = false;
    }
    const std::vector sources{SourceAt(1, {-16777216, -33554432, 0}, 0.0f),
                              SourceAt(2, {16777215, 0, 0}, 0.00001f)};
    const auto zero = Planning::Build(
        sleeping, sources, ledger, schedule, {.cell_budget = 4 * kPlanningCapacity});
    EXPECT_TRUE(zero.sources.empty());
    EXPECT_TRUE(zero.participants.empty());
}

TEST(RegionalWaterPlanning, OffColumnsStaySealedWhileUnseededColumnsCanPrepare) {
    auto ledger = PlanningLedger({{0, 0}});
    auto disabled = ResidentAt(0);
    disabled.initialized = false;
    disabled.resolution = 0;
    auto unseeded = ResidentAt(1);
    unseeded.initialized = false;
    const std::array residents{disabled, unseeded};
    RegionSchedule schedule;
    schedule.due = {{0, 0}};
    const auto plan = Planning::Build(residents, {}, ledger, schedule, {8, 320, true});
    EXPECT_EQ(plan.interiors, std::vector<ChunkID>{unseeded.id});
    EXPECT_EQ(plan.participants, plan.interiors);
    EXPECT_TRUE(plan.faces.empty());
    EXPECT_EQ(plan.preparation_cells, 64u);
    disabled.initialized = true; // Active resolution zero remains invalid.
    const std::array invalid{disabled, unseeded};
    EXPECT_THROW(static_cast<void>(Planning::Build(invalid, {}, ledger, schedule, {8, 320, true})),
                 std::invalid_argument);
}

std::shared_ptr<Chunk>
TransactionChunkAt(const IVec3& coords, std::int32_t depth = 1000, int resolution = 8) {
    auto chunk = std::make_shared<Chunk>(coords);
    FillWater(*chunk, resolution, depth);
    const auto cells = chunk->water_depth_mm.size();
    chunk->water_flow_data.assign(cells, Vec2(0.0f));
    chunk->water_sim_terrain_height.assign(cells, 1.0f);
    chunk->water_rest_level.assign(cells, 0.0f);
    chunk->water_src_mm.assign(cells, 0);
    return chunk;
}

std::shared_ptr<Chunk> TransactionChunk(int x, std::int32_t depth = 1000, int resolution = 8) {
    return TransactionChunkAt({x, 0, 0}, depth, resolution);
}

// Preserve float bit patterns too, so a refused NaN input can be compared exactly.
std::string TransactionBytes(const Chunk& chunk, bool metadata = true) {
    std::string bytes;
    const auto append = [&bytes](const auto& values) {
        if (!values.empty()) {
            bytes.append(reinterpret_cast<const char*>(values.data()),
                         values.size() * sizeof(values.front()));
        }
    };
    append(chunk.water_depth_mm);
    append(chunk.water_bed_mm);
    append(chunk.water_edge_flux);
    append(chunk.water_level_data);
    append(chunk.water_flow_data);
    append(chunk.water_sim_terrain_height);
    append(chunk.water_rest_level);
    append(chunk.water_src_mm);
    const std::array scalars{
        static_cast<std::uint64_t>(chunk.has_water_sim.load()),
        static_cast<std::uint64_t>(chunk.current_water_resolution.load()),
        static_cast<std::uint64_t>(chunk.is_water_sleeping.load()),
        static_cast<std::uint64_t>(chunk.water_mesh_generated.load()),
        static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(chunk.max_water_delta_last_tick)),
        static_cast<std::uint64_t>(chunk.ticks_below_threshold),
        static_cast<std::uint64_t>(chunk.water_mesh_dirty_ticks)};
    append(scalars);
    if (!metadata) {
        return bytes;
    }
    const std::array revisions{static_cast<std::uint64_t>(chunk.water_revision()),
                               chunk.authority_hash_revision(),
                               static_cast<std::uint64_t>(chunk.voxel_revision()),
                               static_cast<std::uint64_t>(chunk.is_water_state_dirty()),
                               static_cast<std::uint64_t>(chunk.has_water_authority()),
                               static_cast<std::uint64_t>(chunk.is_voxel_data_dirty()),
                               static_cast<std::uint64_t>(chunk.sdf_provenance())};
    append(revisions);
    return bytes;
}

TEST(RegionalWaterTransaction, InitializationPublishesWaterAuthority) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    auto ledger = PlanningLedger({{0, 0}});
    const auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    const std::vector chunks{chunk};
    Planning::Transaction stage;
    stage.Begin(ledger, 0, chunks, {});
    stage.PrepareGrid(chunk->get_id(), shield, 8);
    stage.Inject({.target = chunk->get_id(), .cell = 0, .millimetres = 0});
    stage.Publish(&shield);
    EXPECT_TRUE(chunk->has_complete_water_state());
    EXPECT_TRUE(chunk->has_water_authority());
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
    EXPECT_EQ(chunk->water_revision(), 1u);
}

TEST(RegionalWaterTransaction, MirrorRefreshAndCalmTimePublishWaterAuthority) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const bool owned : {false, true}) {
        SCOPED_TRACE(owned);
        auto ledger = PlanningLedger({{0, 0}});
        const auto chunk = TransactionChunk(0, 0);
        if (owned) {
            chunk->set_water_authority();
        }
        chunk->clear_voxel_data_dirty();
        const std::vector chunks{chunk};
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        ASSERT_TRUE(
            stage.StepInterior(chunk->get_id(), shield, {.finite_hydrology = true}).applied);
        if (!owned) {
            stage.FinishInterior(chunk->get_id());
        }
        stage.Publish(&shield);
        EXPECT_EQ(chunk->water_level_data, std::vector<float>(64, 1.0f));
        EXPECT_EQ(chunk->ticks_below_threshold, owned ? 0 : 1);
        EXPECT_TRUE(chunk->has_water_authority());
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_EQ(chunk->water_revision(), 1u);
    }
}

TEST(RegionalWaterTransaction, GenuineMutationsPublishAndRoundTripAfterCleanPreparation) {
    namespace P = Luminumbra::Persistence;
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    // Depth, flux-only decay, sleep, wake, and resolution each publish another revision.
    for (int mutation = 0; mutation < 5; ++mutation) {
        SCOPED_TRACE(mutation);
        auto ledger = PlanningLedger({{0, 0}});
        const auto chunk = TransactionChunk(0, 0);
        const std::vector chunks{chunk};
        {
            Planning::Transaction clean;
            clean.Begin(ledger, 0, chunks, {});
            ASSERT_TRUE(
                clean.StepInterior(chunk->get_id(), shield, {.finite_hydrology = true}).applied);
            clean.Publish(&shield);
        }
        ASSERT_TRUE(chunk->has_water_authority());
        ASSERT_EQ(chunk->water_revision(), 1u);
        chunk->clear_voxel_data_dirty();
        if (mutation == 1) {
            chunk->water_edge_flux[0] = 1;
        }
        if (mutation == 2) {
            chunk->ticks_below_threshold = 119;
        }
        if (mutation == 3) {
            chunk->is_water_sleeping.store(true);
            chunk->max_water_delta_last_tick = 1.0f;
        }
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        if (mutation == 0) {
            stage.Inject({.target = chunk->get_id(), .cell = 0, .millimetres = 7});
        } else if (mutation == 1) {
            ASSERT_TRUE(
                stage.StepInterior(chunk->get_id(), shield, {.finite_hydrology = true}).applied);
            EXPECT_EQ(stage.staged(chunk->get_id())->water_depth_mm, chunk->water_depth_mm);
        } else if (mutation == 4) {
            stage.PrepareGrid(chunk->get_id(), shield, 16);
        } else {
            stage.FinishInterior(chunk->get_id());
        }
        stage.Publish(&shield);
        EXPECT_TRUE(chunk->has_water_authority());
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_EQ(chunk->water_revision(), 2u);
        WorldStreamingState restored;
        std::vector<std::string> errors;
        ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(
            P::SerializeChunkRecordPayloadJson(*chunk), restored, errors, {.strict_water = true}));
        const auto actual = restored.find_chunk(chunk->get_coords());
        ASSERT_NE(actual, nullptr);
        EXPECT_TRUE(actual->same_water_state(*chunk));
    }
}

TEST(RegionalWaterTransaction, GeneratedPlansPreserveCappedCreditAndZeroCandidateDebt) {
    constexpr auto unit = world::water_share::kQ32;
    for (const auto windows : {std::uint64_t{0},
                               std::uint64_t{1},
                               std::uint64_t{2},
                               world::water_share::kMaxWindowBudget}) {
        SCOPED_TRACE(windows);
        auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}});
        ASSERT_TRUE(ledger.set_water_debts(
            {{{0, 0}, unit / 2}, {{1, 0}, world::water_share::kMaxDebt}, {{2, 0}, 31}}));
        ledger.set_water_cursor({1, 0}, std::numeric_limits<std::uint64_t>::max());
        auto sleeping = ResidentAt(32);
        sleeping.awake = false;
        const std::vector residents{ResidentAt(0), ResidentAt(1), sleeping};
        RegionSchedule schedule;
        schedule.due = {{0, 0}, {1, 0}};
        const auto plan = Planning::Build(
            residents, {}, ledger, schedule, {.cell_budget = windows * kPlanningCapacity});
        ASSERT_EQ(plan.regions.size(), 2u);
        EXPECT_EQ(plan.regions[0].windows, std::min(windows, std::uint64_t{2}));
        EXPECT_EQ(plan.regions[0].debt, unit / 2);
        EXPECT_EQ(plan.regions[1].candidates, 0u);
        EXPECT_EQ(plan.regions[1].debt, world::water_share::kMaxDebt);
        const auto before = ledger.encode();
        std::vector<std::shared_ptr<Chunk>> chunks;
        for (const auto id : plan.participants) {
            chunks.push_back(TransactionChunk(Chunk::decode_id(id).x));
        }
        Planning::Transaction stage;
        stage.Begin(ledger, schedule.tick, chunks, plan.regions);
        EXPECT_EQ(stage.participants_visited(), plan.participants.size());
        EXPECT_EQ(ledger.encode(), before);
        stage.Publish();
        for (const auto& region : plan.regions) {
            EXPECT_EQ(ledger.records().at(region.owner).water_cursor, region.next_cursor);
            EXPECT_EQ(ledger.water_debts().at(region.owner), region.debt);
        }
        EXPECT_EQ(ledger.water_debts().at({2, 0}), 31u);
        EXPECT_EQ(ledger.records().at({1, 0}).water_cursor,
                  std::numeric_limits<std::uint64_t>::max());
    }
}

TEST(RegionalWaterTransaction, GeneratedCadencePlanPublishesFundedPairsAndBorders) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    auto& records = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
    for (auto& [owner, record] : records) {
        static_cast<void>(owner);
        record.cadence_shift = 1;
        record.cadence_phase = 1;
    }
    static_cast<void>(ledger.schedule(WorldClock(3)));
    RegionSchedule schedule;
    schedule.tick = 3;
    schedule.due = {{0, 0}, {1, 0}};
    const std::vector residents{ResidentAt(0), ResidentAt(1), ResidentAt(31), ResidentAt(32)};
    const auto plan =
        Planning::Build(residents, {}, ledger, schedule, {.cell_budget = 6 * kPlanningCapacity});
    EXPECT_EQ(plan.border_windows, 2u);
    EXPECT_EQ(plan.allocated_windows, 4u);
    ASSERT_EQ(plan.interiors.size(), 4u);
    ASSERT_EQ(plan.faces.size(), 2u);
    std::vector<std::shared_ptr<Chunk>> chunks;
    for (const auto id : plan.participants) {
        chunks.push_back(TransactionChunk(Chunk::decode_id(id).x));
    }
    Planning::Transaction stage;
    stage.Begin(ledger, schedule.tick, chunks, plan.regions);
    for (const auto id : plan.interiors) {
        ASSERT_TRUE(stage.StepInterior(id, shield, {}).applied);
    }
    for (const auto& face : plan.faces) {
        ASSERT_TRUE(stage.StepFace(face.positive, face.other, face.is_x).applied);
    }
    stage.Publish();
    for (const auto& region : plan.regions) {
        EXPECT_EQ(ledger.records().at(region.owner).water_cursor, region.next_cursor);
        EXPECT_EQ(region.debt, 0u);
        EXPECT_FALSE(ledger.water_debts().contains(region.owner));
    }
}

TEST(RegionalWaterTransaction, LateKernelFailureDiscardsAllPartialWorkAndNotifications) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 19}, {{1, 0}, 23}}));
    const std::vector chunks{TransactionChunk(0),
                             TransactionChunk(32, std::numeric_limits<std::int32_t>::max())};
    auto changes = std::make_shared<ChunkWaterChanges>();
    chunks[0]->bind_water_changes(changes);
    const auto before_a = TransactionBytes(*chunks[0]), before_b = TransactionBytes(*chunks[1]);
    const auto before_ledger = ledger.encode();
    const std::vector<Planning::RegionPlan> regions{
        {.owner = {0, 0}, .next_cursor = 7, .debt = 0},
        {.owner = {1, 0}, .next_cursor = 9, .debt = 29}};
    Planning::Transaction stage;
    stage.Begin(ledger, 0, chunks, regions);
    ASSERT_TRUE(stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 2}).applied);
    ASSERT_NE(stage.staged(chunks[0]->get_id())->water_depth_mm, chunks[0]->water_depth_mm);
    EXPECT_THROW(stage.StepInterior(chunks[1]->get_id(), shield, {.rain_mm = 1}),
                 std::invalid_argument);
    EXPECT_FALSE(stage.pending());
    EXPECT_THROW(stage.Publish(), std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before_a);
    EXPECT_EQ(TransactionBytes(*chunks[1]), before_b);
    EXPECT_EQ(ledger.encode(), before_ledger);
    std::vector<ChunkID> notifications;
    changes->take(notifications);
    EXPECT_TRUE(notifications.empty());
}

TEST(RegionalWaterTransaction, PublishCommitsAllFieldsAndSparseRegistersWithConservedMass) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}});
    for (std::int32_t x = 3; x < 259; ++x) {
        ledger.mark_edited({x, 0}, WorldClock{});
    }
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 19}, {{2, 0}, 31}}));
    const std::vector chunks{TransactionChunk(31, 1500), TransactionChunk(32, 500)};
    const std::vector<Planning::RegionPlan> regions{
        {.owner = {0, 0}, .next_cursor = 7}, {.owner = {1, 0}, .next_cursor = 9, .debt = 29}};
    Planning::Transaction stage;
    const auto before = Mass(*chunks[0]) + Mass(*chunks[1]);
    const auto ledger_before = ledger.encode();
    stage.Begin(ledger, 0, chunks, regions);
    EXPECT_EQ(stage.participants_visited(), chunks.size());
    ASSERT_TRUE(stage.StepInterior(chunks[0]->get_id(), shield, {}).applied);
    ASSERT_TRUE(stage.StepFace(chunks[0]->get_id(), chunks[1]->get_id(), true).applied);
    EXPECT_EQ(ledger.encode(), ledger_before);
    std::vector<std::string> expected;
    for (const auto& chunk : chunks) {
        const auto* staged = stage.staged(chunk->get_id());
        ASSERT_NE(staged, nullptr);
        expected.push_back(TransactionBytes(*staged, false));
    }
    EXPECT_EQ(Mass(*stage.staged(chunks[0]->get_id())) + Mass(*stage.staged(chunks[1]->get_id())),
              before);
    stage.Publish();
    EXPECT_FALSE(stage.pending());
    EXPECT_EQ(Mass(*chunks[0]) + Mass(*chunks[1]), before);
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        const auto& chunk = chunks[i];
        EXPECT_EQ(chunk->water_revision(), 1u);
        EXPECT_EQ(chunk->authority_hash_revision(), 1u);
        EXPECT_TRUE(chunk->has_water_authority());
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_FALSE(chunk->is_water_state_dirty());
        EXPECT_EQ(TransactionBytes(*chunk, false), expected[i]);
    }
    EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, 7u);
    EXPECT_EQ(ledger.records().at({1, 0}).water_cursor, 9u);
    EXPECT_FALSE(ledger.water_debts().contains({0, 0}));
    EXPECT_EQ(ledger.water_debts().at({1, 0}), 29u);
    EXPECT_EQ(ledger.water_debts().at({2, 0}), 31u);
}

TEST(RegionalWaterTransaction, RepeatedBackwardAndOverlappingStagesRefuseAndRollbackIsExplicit) {
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0)};
    Planning::Transaction stage;
    stage.Begin(ledger, 0, chunks, {});
    EXPECT_THROW(stage.Begin(ledger, 0, chunks, {}), std::invalid_argument);
    EXPECT_TRUE(stage.pending());
    stage.Publish();
    const auto before = TransactionBytes(*chunks[0]);
    EXPECT_THROW(stage.Publish(), std::invalid_argument);
    EXPECT_THROW(stage.Begin(ledger, 0, chunks, {}), std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    const WorldClock clock(1);
    static_cast<void>(ledger.schedule(clock));
    stage.Begin(ledger, clock.tick(), chunks, {});
    stage.Rollback();
    stage.Rollback();
    EXPECT_FALSE(stage.pending());
    EXPECT_THROW(stage.Begin(ledger, clock.tick(), chunks, {}), std::invalid_argument);
    EXPECT_THROW(stage.Begin(ledger, 0, chunks, {}), std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
}

// Occupy the sole worker until the owner has staged and published water.
// Shared ownership and release during unwinding keep assertion exits safe.
class TransactionMeshGate {
public:
    TransactionMeshGate(JobSystem& jobs, SHIELD_WorldSystem& shield)
        : m_shield(shield) {
        const auto state = m_state;
        jobs.dispatch([state]() {
            state->entered.count_down();
            state->released.wait();
        });
        state->entered.wait();
    }
    TransactionMeshGate(const TransactionMeshGate&) = delete;
    TransactionMeshGate& operator=(const TransactionMeshGate&) = delete;
    ~TransactionMeshGate() {
        Release();
        m_shield.quiesce_streaming_jobs_for_save();
    }
    void Release() {
        if (!m_released) {
            m_released = true;
            m_state->released.count_down();
        }
    }

private:
    struct State {
        std::latch entered{1}, released{1};
    };
    SHIELD_WorldSystem& m_shield;
    std::shared_ptr<State> m_state = std::make_shared<State>();
    bool m_released = false;
};

TEST(RegionalWaterTransaction, DispatchedMeshingSnapshotSurvivesStagingAndPublish) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem shield(&jobs, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0, 999000)};
    chunks[0]->water_level_data.assign(64, 1000.0f);
    // Exact full terrain storage makes this an admitted mesh job, with a water
    // surface high enough that procedural shoreline clipping cannot affect it.
    chunks[0]->sdf_data.assign(static_cast<std::size_t>(CHUNK_SIZE_X + 1) *
                                   static_cast<std::size_t>(CHUNK_SIZE_Y + 1) *
                                   static_cast<std::size_t>(CHUNK_SIZE_Z + 1),
                               -1.0f);
    // Adoption preserves Unloaded; explicitly admit this generated terrain for meshing.
    chunks[0]->set_state(ChunkState::Idle);
    ASSERT_TRUE(shield.adopt_streamed_chunk(chunks[0]));
    entt::registry registry;
    TransactionMeshGate gate(jobs, shield);
    shield.begin_tick(0);
    shield.update(registry, Vec3(8.0f), nullptr, false);
    ASSERT_EQ(chunks[0]->get_state(), ChunkState::Meshing);
    ASSERT_EQ(chunks[0]->pending_lod.load(), 0);
    ASSERT_FALSE(chunks[0]->pending_mesh_ready.load());
    const auto live_before = TransactionBytes(*chunks[0]);
    Planning::Transaction stage;
    stage.Begin(ledger, 0, chunks, {});
    ASSERT_TRUE(stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 3}).applied);
    EXPECT_EQ(TransactionBytes(*chunks[0]), live_before);
    stage.Publish();
    EXPECT_NE(TransactionBytes(*chunks[0]), live_before);
    gate.Release();
    shield.quiesce_streaming_jobs_for_save();
    EXPECT_TRUE(chunks[0]->pending_mesh_ready.load());
    EXPECT_FALSE(chunks[0]->pending_mesh_failed.load());
    ASSERT_EQ(chunks[0]->pending_water_mesh_vertices.size(), 64u * 4u);
    for (const auto& vertex : chunks[0]->pending_water_mesh_vertices) {
        EXPECT_EQ(vertex.position.y, 1000.0f);
    }
}

TEST(RegionalWaterTransaction, InvalidShapesAndNonfiniteInputsRefuseBeforeAnyWrite) {
    for (int fault = 0; fault < 16; ++fault) {
        SCOPED_TRACE(fault);
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0), TransactionChunk(1)};
        auto& chunk = *chunks[1];
        if (fault == 0) {
            chunk.water_bed_mm.pop_back();
        }
        if (fault == 1) {
            chunk.water_edge_flux.pop_back();
        }
        if (fault == 2) {
            chunk.water_depth_mm.front() = -1;
        }
        if (fault == 3) {
            chunk.water_flow_data.clear();
        }
        if (fault == 4) {
            chunk.current_water_resolution.store(3);
        }
        if (fault == 5) {
            chunk.has_water_sim.store(false);
        }
        if (fault == 6) {
            chunk.water_sim_terrain_height[0] = std::numeric_limits<float>::infinity();
        }
        if (fault == 7) {
            chunk.water_level_data[0] = std::numeric_limits<float>::quiet_NaN();
        }
        if (fault == 8) {
            chunk.water_rest_level[0] = std::numeric_limits<float>::infinity();
        }
        if (fault == 9) {
            chunk.water_flow_data[0].y = std::numeric_limits<float>::infinity();
        }
        if (fault == 10) {
            chunk.max_water_delta_last_tick = std::numeric_limits<float>::quiet_NaN();
        }
        if (fault == 11) {
            chunk.water_src_mm.pop_back();
        }
        if (fault == 12) {
            chunk.water_rest_level.pop_back();
        }
        if (fault == 13) {
            chunk.ticks_below_threshold = -1;
        }
        if (fault == 14) {
            chunk.water_mesh_dirty_ticks = 16;
        }
        if (fault == 15) {
            chunk.max_water_delta_last_tick = -1.0f;
        }
        const auto before_a = TransactionBytes(*chunks[0]), before_b = TransactionBytes(chunk);
        const auto before_ledger = ledger.encode();
        Planning::Transaction stage;
        EXPECT_THROW(stage.Begin(ledger, 0, chunks, {}), std::invalid_argument);
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(TransactionBytes(*chunks[0]), before_a);
        EXPECT_EQ(TransactionBytes(chunk), before_b);
        EXPECT_EQ(ledger.encode(), before_ledger);
    }
}

TEST(RegionalWaterTransaction, InvalidIdentitiesOwnersPatchesAndTicksRefuseUnchanged) {
    for (int fault = 0; fault < 10; ++fault) {
        SCOPED_TRACE(fault);
        auto ledger = PlanningLedger({{0, 0}});
        auto chunk = TransactionChunk(0);
        std::vector chunks{chunk};
        std::vector<Planning::RegionPlan> regions{{.owner = {0, 0}, .debt = 1}};
        std::uint64_t tick = 0;
        if (fault == 0) {
            chunks.push_back(chunk);
        }
        if (fault == 1) {
            chunks.push_back(nullptr);
        }
        if (fault == 2) {
            chunks.push_back(TransactionChunk(32));
        }
        if (fault == 3) {
            regions[0].owner = {1, 0};
        }
        if (fault == 4) {
            regions.push_back(regions.front());
        }
        if (fault == 5) {
            regions[0].debt = ActiveRegionLedger::kMaxWaterDebt + 1;
        }
        if (fault == 6) {
            regions[0].cadence_shift = 1;
        }
        if (fault == 7) {
            tick = 1;
        }
        if (fault == 8) {
            tick = WorldClock::kTickLimit;
        }
        if (fault == 9) {
            chunks.push_back(TransactionChunk(Chunk::kPackedMaxXz + 1));
        }
        const auto before = TransactionBytes(*chunk), before_ledger = ledger.encode();
        Planning::Transaction stage;
        EXPECT_THROW(stage.Begin(ledger, tick, chunks, regions), std::invalid_argument);
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(TransactionBytes(*chunk), before);
        EXPECT_EQ(ledger.encode(), before_ledger);
    }
}

TEST(RegionalWaterTransaction, EmptyStagesUnchangedPublicationAndExplicitRollbackAreSafe) {
    auto ledger = PlanningLedger({{0, 0}});
    Planning::Transaction empty;
    empty.Begin(ledger, 0, {}, {});
    EXPECT_EQ(empty.participants_visited(), 0u);
    EXPECT_EQ(empty.staged(0), nullptr);
    empty.Publish();
    const std::vector chunks{TransactionChunk(0)};
    const auto before = TransactionBytes(*chunks[0]);
    Planning::Transaction unchanged;
    unchanged.Begin(ledger, 0, chunks, {});
    unchanged.Publish();
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    Planning::Transaction cancelled;
    cancelled.Begin(ledger, 0, chunks, {});
    cancelled.Rollback();
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
}

TEST(RegionalWaterTransaction, CountCapsRefuseBeforeVisitingOrCopyingParticipants) {
    auto ledger = PlanningLedger({{0, 0}});
    Planning::Transaction stage;
    const std::vector<std::shared_ptr<Chunk>> oversized(Planning::kMaxResidents + 1);
    EXPECT_THROW(stage.Begin(ledger, 0, oversized, {}), std::invalid_argument);
    EXPECT_EQ(stage.participants_visited(), 0u);
    const std::vector<Planning::RegionPlan> patches(
        static_cast<std::size_t>(ActiveRegionLedger::kMaxRegions) + 1);
    EXPECT_THROW(stage.Begin(ledger, 0, {}, patches), std::invalid_argument);
    EXPECT_EQ(stage.participants_visited(), 0u);
    EXPECT_FALSE(stage.pending());
}

TEST(RegionalWaterTransaction, SparseDebtPreparationRefusesTheFileCapBeforeAnyWrite) {
    ActiveRegionLedger ledger;
    for (std::uint32_t i = 0; i < ActiveRegionLedger::kMaxRegions; ++i) {
        ledger.mark_edited(
            {static_cast<std::int32_t>(i % 1024u), static_cast<std::int32_t>(i / 1024u)},
            WorldClock{});
    }
    const std::vector<Planning::RegionPlan> patches{{.owner = {0, 0}, .next_cursor = 7, .debt = 1}};
    Planning::Transaction stage;
    EXPECT_THROW(stage.Begin(ledger, 0, {}, patches), std::invalid_argument);
    EXPECT_FALSE(stage.pending());
    EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, 0u);
    EXPECT_TRUE(ledger.water_debts().empty());
}

TEST(RegionalWaterTransaction, EmptyGridsCanStageButCannotExecuteAndFrozenOwnersRefuse) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{std::make_shared<Chunk>(IVec3(0))};
    const auto before = TransactionBytes(*chunks[0]);
    Planning::Transaction stage;
    stage.Begin(ledger, 0, chunks, {});
    EXPECT_THROW(stage.StepInterior(chunks[0]->get_id(), shield, {}), std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    auto& record =
        const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records()).at({0, 0});
    record.state = RegionState::Frozen;
    Planning::Transaction frozen;
    EXPECT_THROW(frozen.Begin(ledger, 0, chunks, {}), std::invalid_argument);
    const std::vector<Planning::RegionPlan> regions{{.owner = {0, 0}, .debt = 1}};
    EXPECT_THROW(frozen.Begin(ledger, 0, {}, regions), std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
}

TEST(RegionalWaterTransaction, NegativeKernelInputsAbort) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    const std::array<WaterKernels::InteriorInputs, 3> inputs{
        WaterKernels::InteriorInputs{.rain_mm = -1},
        WaterKernels::InteriorInputs{.evap_mm = -1},
        WaterKernels::InteriorInputs{.weather_scale_mm = -1}};
    for (const auto& input : inputs) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0), TransactionChunk(1)};
        const auto before = TransactionBytes(*chunks[0]);
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        EXPECT_THROW(stage.StepInterior(chunks[0]->get_id(), shield, input), std::invalid_argument);
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    }
}

TEST(RegionalWaterTransaction, UnknownChunksAndReversedFacesAbort) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const bool interior : {false, true}) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0), TransactionChunk(1)};
        const auto before = TransactionBytes(*chunks[0]);
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        if (interior) {
            EXPECT_THROW(stage.StepInterior(Chunk::calculate_id({2, 0, 0}), shield, {}),
                         std::invalid_argument);
        } else {
            EXPECT_THROW(stage.StepFace(chunks[1]->get_id(), chunks[0]->get_id(), true),
                         std::invalid_argument);
        }
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    }
}

TEST(RegionalWaterTransaction, ChangedLedgerTickRefusesPublicationAfterStaging) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0)};
    const auto before = TransactionBytes(*chunks[0]);
    Planning::Transaction stage;
    stage.Begin(ledger, 0, chunks, {});
    ASSERT_TRUE(stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 1}).applied);
    static_cast<void>(ledger.schedule(WorldClock(1)));
    const auto scheduled = ledger.encode();
    EXPECT_THROW(stage.Publish(), std::invalid_argument);
    EXPECT_FALSE(stage.pending());
    EXPECT_EQ(ledger.encode(), scheduled);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
}

TEST(RegionalWaterTransaction, EveryResolutionAccountsRainEvaporationAndConservesPublication) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const int resolution : {4, 8, 16, 32}) {
        SCOPED_TRACE(resolution);
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0, 1000, resolution)};
        const auto before = Mass(*chunks[0]);
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        const auto result =
            stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 3, .evap_mm = 2});
        ASSERT_TRUE(result.applied);
        EXPECT_GT(result.source_mm, 0);
        EXPECT_GT(result.sink_mm, 0);
        const auto expected = before + result.source_mm - result.sink_mm;
        EXPECT_EQ(Mass(*stage.staged(chunks[0]->get_id())), expected);
        EXPECT_EQ(Mass(*chunks[0]), before);
        stage.Publish();
        EXPECT_EQ(Mass(*chunks[0]), expected);
    }
}

TEST(RegionalWaterTransaction, MaximumLegalDepthsConserveAcrossResolutionsAndAccountingSigns) {
    constexpr auto maximum = std::numeric_limits<std::int32_t>::max();
    constexpr auto footprint = std::int64_t{4} * CHUNK_SIZE_X * CHUNK_SIZE_Z;
    constexpr auto max_chunk_volume = maximum * footprint;
    // Even the participant cap at maximum depths stays representable. Check via
    // division so this assertion cannot itself overflow if the caps change.
    EXPECT_LE(
        Planning::kMaxResidents,
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / max_chunk_volume));
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const int resolution : {4, 8, 16, 32}) {
        SCOPED_TRACE(resolution);
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0, maximum, resolution),
                                 TransactionChunk(1, maximum, resolution)};
        const auto before = TransactionBytes(*chunks[0]);
        const auto ledger_before = ledger.encode();
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        const auto evaporated = stage.StepInterior(chunks[0]->get_id(), shield, {.evap_mm = 1});
        ASSERT_TRUE(evaporated.applied);
        const auto cells = static_cast<std::int64_t>(resolution) * resolution;
        EXPECT_EQ(evaporated.depth_before, maximum * cells);
        EXPECT_EQ(evaporated.depth_after, (maximum - 1) * cells);
        EXPECT_EQ(evaporated.sink_mm, cells);
        const auto rained = stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 1});
        ASSERT_TRUE(rained.applied);
        EXPECT_EQ(rained.source_mm, cells);
        EXPECT_EQ(rained.depth_after, maximum * cells);
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        EXPECT_EQ(ledger.encode(), ledger_before);
        ASSERT_NO_THROW(stage.Publish());
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(Mass(*chunks[0]) + Mass(*chunks[1]), std::int64_t{2} * maximum * cells);
        EXPECT_EQ(ledger.encode(), ledger_before);
    }
}

TEST(RegionalWaterTransaction, ExistingRevisionsAdvanceOnceAndStaleStagesRefuse) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const bool stale : {false, true}) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0)};
        chunks[0]->mark_water_state_dirty();
        chunks[0]->mark_water_data_dirty();
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        ASSERT_TRUE(stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 2}).applied);
        EXPECT_EQ(chunks[0]->water_revision(), 1u);
        if (stale) {
            chunks[0]->mark_water_state_dirty();
            const auto before = TransactionBytes(*chunks[0]);
            EXPECT_THROW(stage.Publish(), std::invalid_argument);
            EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        } else {
            stage.Publish();
            EXPECT_EQ(chunks[0]->water_revision(), 2u);
            EXPECT_EQ(chunks[0]->authority_hash_revision(), 2u);
        }
    }
}
} // namespace

namespace {
RegionSchedule ExecutionSchedule(std::uint64_t tick, std::initializer_list<RegionKey> due) {
    RegionSchedule schedule;
    schedule.tick = tick;
    schedule.due = due;
    return schedule;
}

auto CompletionBytes(const std::vector<Luminumbra::world::RegionWork>& work) {
    std::vector<std::tuple<RegionKey, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>>
        result;
    for (const auto& item : work) {
        result.emplace_back(
            item.key, item.region_ticks, item.entity_updates, item.water_cells, item.page_updates);
    }
    return result;
}

// Serial timing baselines have no worker counter. Participation checks require a positive count.
std::size_t WorkerCells(const auto& water) {
    if constexpr (requires { water.regional_worker_cells(); }) {
        return water.regional_worker_cells();
    }
    return 0;
}

struct WorkerWaterScene {
    // Eight X borders, eight Z borders and all 64 interiors at 16x16.
    static constexpr std::uint64_t kFullBudget = (32 + 64) * (2 * 256 + 4 * 16);
    SHIELD_WorldSystem shield{nullptr, nullptr, TerrainGenParams{}, 1337};
    WeatherSystem weather{1337};
    WaterSystem water;
    ActiveRegionLedger ledger = PlanningLedger({{0, 0}, {1, 0}, {0, 1}, {1, 1}});
    entt::registry registry;
    WorldStreamingState state;
    std::vector<std::shared_ptr<Chunk>> chunks;
    std::vector<world::RegionWork> completed;

    explicit WorkerWaterScene(JobSystem* pool, bool borders = true)
        : water(pool, &shield) {
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        water.SetHydrology(false, 3, 1);
        water.SetWeatherRain(&weather, 25);
        ledger.set_local_anchor(Vec3(512, 0, 512));
        const auto source = registry.create();
        registry.emplace<Components::TransformComponent>(source).position =
            Vec3(511.5f, 0.0f, 511.5f);
        registry.emplace<Components::FlowingWaterSourceComponent>(source).flow_rate = 1.0f;
        const int first = borders ? 28 : 27;
        const int end = borders ? 36 : 32;
        for (int z = first; z < end; ++z) {
            for (int x = first; x < end; ++x) {
                const auto depth = 1000 + (x < 32 ? 2000 : 0) + (z < 32 ? 1000 : 0);
                auto chunk = TransactionChunkAt({x, 0, z}, depth, 16);
                chunk->set_state(ChunkState::Idle);
                chunk->water_src_mm.clear();
                chunk->water_mesh_generated.store(true);
                chunk->water_mesh_dirty_ticks = 14;
                chunk->water_depth_mm.front() += 321;
                EXPECT_TRUE(state.insert_chunk(chunk));
                chunks.push_back(std::move(chunk));
            }
        }
    }

    void Step(std::uint64_t tick, std::uint64_t budget = kFullBudget) {
        const auto& schedule = ledger.schedule(WorldClock(tick));
        completed.clear();
        water.UpdateRegional(registry, chunks, ledger, schedule, completed, budget);
    }

    std::uint64_t Digest() const {
        return Persistence::ComputeWorldStreamingStateSessionDigest(state, 0);
    }
};

struct WaterFieldSource : RegionalFieldSource {
    WorldClock field_clock;
    std::function<void()> on_sample;

    const WorldClock& GetWorldClock() const override {
        return field_clock;
    }
    Vec2 SampleRegionalWind(const Vec3&, WindLayer) const override {
        return Vec2(0.0f);
    }
    WeatherSample SampleRegionalWeather(const Vec3&) const override {
        if (on_sample) {
            on_sample();
        }
        return {};
    }
    float SampleRegionalAether(const Vec3&) const override {
        return 0.0f;
    }
    std::string ComputeRegionalWindSubHash() const override {
        return {};
    }
    std::string ComputeRegionalWeatherSubHash() const override {
        return {};
    }
    std::string ComputeRegionalAetherSubHash() const override {
        return {};
    }
};

struct ParallelWaterFieldSource final : WaterFieldSource {
    bool CanSampleRegionalWeatherInParallel() const noexcept override {
        return true;
    }
};

TEST(RegionalWaterWorkers, UnverifiedWeatherAndReboundWindStayOnOwner) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    WaterFieldSource unverified;
    world::GameSession session;
    ASSERT_NO_FATAL_FAILURE(PrepareWaterSession(session, root, jobs));
    WorkerWaterScene scene(&jobs, false);
    // Block the sole worker so an unsafe dispatch is observable without deadlocking.
    TransactionMeshGate gate(jobs, scene.shield);
    scene.weather.BindRegionalSession(unverified);
    EXPECT_FALSE(scene.weather.CanSamplePrecipitationInParallel());
    scene.Step(1, 4096);
    EXPECT_EQ(jobs.get_runtime_stats().high_priority_queue_depth, 0u);

    scene.weather.BindRegionalSession(session);
    auto& wind = *session.GetWindFieldSystem();
    wind.BindRegionalSession(session);
    EXPECT_TRUE(scene.weather.CanSamplePrecipitationInParallel());
    wind.BindRegionalSession(unverified);
    EXPECT_FALSE(scene.weather.CanSamplePrecipitationInParallel());
    std::size_t samples = 0;
    wind.BindRegionalBackend(
        [&samples](const Vec3&, WindLayer) {
            const Persistence::WorldSaveService::LiveSaveOwnership ownership;
            ++samples;
            return Vec2(0.0f);
        },
        [] { return std::string{}; });
    EXPECT_FALSE(scene.weather.CanSamplePrecipitationInParallel());
    scene.Step(2, 4096);
    EXPECT_EQ(samples, 7u * 256);
    EXPECT_EQ(jobs.get_runtime_stats().high_priority_queue_depth, 0u);
    wind.BindRegionalSession(session);
    EXPECT_TRUE(scene.weather.CanSamplePrecipitationInParallel());
}

TEST(RegionalWaterWorkers, WorkerUsesOwnerRoundingAndRestoresItsEnvironment) {
    JobSystem jobs;
    jobs.startup(1);
    const int owner_mode = std::fegetround();
    ASSERT_NE(owner_mode, -1);
    const int worker_mode = owner_mode == FE_DOWNWARD ? FE_UPWARD : FE_DOWNWARD;
    int before = -1;
    jobs.wait(jobs.dispatch_batch({[&] {
        if (std::fesetround(worker_mode) == 0) {
            before = std::fegetround();
        }
    }}));
    ASSERT_EQ(before, worker_mode);

    ParallelWaterFieldSource source;
    WorkerWaterScene serial(nullptr, false), parallel(&jobs, false);
    for (auto* scene : {&serial, &parallel}) {
        scene->registry.clear();
        scene->water.SetHydrology(true, 1, 0);
        scene->weather.BindRegionalSession(source);
        scene->weather.AdoptRegionalWeather(0, Vec3(0.0f), {}, {});
        for (const auto& chunk : scene->chunks) {
            std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 1000);
        }
    }
    serial.Step(1, 4 * 576);
    std::promise<void> claimed;
    const auto ready = claimed.get_future();
    int during = -1;
    bool owner_waited = false;
    source.on_sample = [&] {
        if (jobs.is_current_worker()) {
            if (during == -1) {
                during = std::fegetround();
                claimed.set_value();
            }
        } else if (!owner_waited) {
            owner_waited = true;
            EXPECT_EQ(ready.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        }
    };
    parallel.Step(1, 4 * 576);
    ASSERT_EQ(parallel.water.regional_work().visits.size(), 4u);
    EXPECT_GT(WorkerCells(parallel.water), 0u);
    EXPECT_EQ(during, owner_mode);
    int after = -1;
    jobs.wait(jobs.dispatch_batch({[&] {
        after = std::fegetround();
    }}));
    EXPECT_EQ(after, worker_mode);
    EXPECT_EQ(std::fegetround(), owner_mode);
    EXPECT_EQ(parallel.Digest(), serial.Digest());
    EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(parallel.state),
              Persistence::ComputeWorldStreamingStateHash(serial.state));
    for (const auto id : serial.water.regional_work().visits) {
        const auto expected = serial.state.find_chunk(id);
        const auto actual = parallel.state.find_chunk(id);
        ASSERT_TRUE(expected);
        ASSERT_TRUE(actual);
        EXPECT_EQ(expected->water_depth_mm.front(), 1001);
        EXPECT_EQ(TransactionBytes(*actual), TransactionBytes(*expected));
    }
}

TEST(RegionalWaterWorkers, StagedBatchMatchesIndividualCheckedSteps) {
    JobSystem jobs;
    jobs.startup(4);
    WorkerWaterScene reference(nullptr), batched(&jobs);
    std::vector<Planning::Resident> residents;
    for (const auto& chunk : reference.chunks) {
        residents.push_back({.id = chunk->get_id(), .resolution = 16});
    }
    const auto sources = std::to_array({SourceAt(0, Vec3(511.5f, 0.0f, 511.5f))});
    const auto& schedule = reference.ledger.schedule(WorldClock(1));
    const auto plan = Planning::Build(
        residents, sources, reference.ledger, schedule, {16, WorkerWaterScene::kFullBudget, true});
    ASSERT_EQ(plan.interiors.size(), reference.chunks.size());
    ASSERT_EQ(plan.sources.size(), 1u);
    Planning::Transaction stage;
    stage.BeginSourceActivity(reference.ledger, 1, reference.chunks, plan.regions);
    for (const auto id : plan.interiors) {
        stage.PrepareGrid(id, reference.shield, 16);
        if (id == plan.sources.front().target) {
            stage.Inject(plan.sources.front());
        }
        const auto result = stage.StepInterior(id,
                                               reference.shield,
                                               {.finite_hydrology = false,
                                                .rain_mm = 3,
                                                .evap_mm = 1,
                                                .weather_rain = &reference.weather,
                                                .weather_scale_mm = 25});
        ASSERT_TRUE(result.applied);
        stage.FinishInterior(id);
    }
    for (const auto& face : plan.faces) {
        ASSERT_TRUE(stage.StepFace(face.positive, face.other, face.is_x).applied);
    }
    stage.Publish(&reference.shield);
    batched.Step(1);
    for (std::size_t i = 0; i < reference.chunks.size(); ++i) {
        EXPECT_EQ(TransactionBytes(*reference.chunks[i]), TransactionBytes(*batched.chunks[i]));
        EXPECT_EQ(reference.chunks[i]->water_mesh_invalidation_version,
                  batched.chunks[i]->water_mesh_invalidation_version);
    }
    EXPECT_EQ(reference.ledger.encode(), batched.ledger.encode());
}

TEST(RegionalWaterWorkers, IntersectingBordersMatchSerialBytesAndHashes) {
    for (const auto count : std::to_array<std::size_t>({1, 4})) {
        SCOPED_TRACE(count);
        JobSystem jobs;
        jobs.startup(count);
        WorkerWaterScene serial(nullptr), parallel(&jobs);
        std::reverse(parallel.chunks.begin(), parallel.chunks.end());
        std::size_t worker_cells = 0;
        for (std::uint64_t tick = 1; tick <= 12; ++tick) {
            SCOPED_TRACE(tick);
            serial.Step(tick);
            parallel.Step(tick);
            const auto& work = parallel.water.regional_work();
            ASSERT_EQ(work.visits.size(), 64u);
            ASSERT_EQ(work.border_windows, 32u);
            EXPECT_LE(work.total_cells, WorkerWaterScene::kFullBudget);
            EXPECT_GT(parallel.water.debug_source_injected_mm(), 0);
            EXPECT_EQ(WorkerCells(serial.water), 0u);
            EXPECT_LE(WorkerCells(parallel.water), work.visits.size() * 256);
            EXPECT_EQ(WorkerCells(parallel.water) % 256, 0u);
            worker_cells += WorkerCells(parallel.water);
            EXPECT_EQ(work, serial.water.regional_work());
            EXPECT_EQ(parallel.ledger.encode(), serial.ledger.encode());
            EXPECT_EQ(CompletionBytes(parallel.completed), CompletionBytes(serial.completed));
            EXPECT_EQ(parallel.water.mesh_invalidations(), serial.water.mesh_invalidations());
            EXPECT_EQ(parallel.Digest(), serial.Digest());
            for (const auto& reference : serial.chunks) {
                const auto actual = parallel.state.find_chunk(reference->get_id());
                ASSERT_TRUE(actual);
                EXPECT_EQ(TransactionBytes(*actual), TransactionBytes(*reference));
                EXPECT_EQ(actual->water_mesh_invalidation_version,
                          reference->water_mesh_invalidation_version);
            }
            if (tick == 1) {
                const auto corner = parallel.state.find_chunk(Chunk::calculate_id({31, 0, 31}));
                ASSERT_TRUE(corner);
                // Both outgoing edges of the same spring cell cross region boundaries.
                ASSERT_EQ(corner->water_edge_flux.size(), 512u);
                EXPECT_GT(corner->water_edge_flux[510], 0);
                EXPECT_GT(corner->water_edge_flux[511], 0);
            }
        }
        EXPECT_GT(worker_cells, 0u);
        EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(parallel.state),
                  Persistence::ComputeWorldStreamingStateHash(serial.state));
        parallel.water.ResetRegionalTimeline();
        EXPECT_EQ(WorkerCells(parallel.water), 0u);
    }
}

TEST(RegionalWaterWorkers, TinyAndBusyWindowsKeepQueuedWorkBounded) {
    JobSystem jobs;
    jobs.startup(1);
    WorkerWaterScene scene(&jobs, false);
    TransactionMeshGate gate(jobs, scene.shield);
    scene.Step(1, 3 * 576);
    ASSERT_EQ(scene.water.regional_work().visits.size(), 3u);
    EXPECT_EQ(jobs.get_runtime_stats().queue_depth, 0u);
    std::size_t samples = 0;
    scene.weather.BindRegionalBackend(
        [&samples](const Vec3&) {
            ++samples;
            return WeatherSample{};
        },
        [] { return std::string{}; });
    scene.Step(2, 4096);
    EXPECT_EQ(samples, 7u * 256);
    EXPECT_EQ(jobs.get_runtime_stats().queue_depth, 0u);
    scene.weather.BindRegionalBackend({}, {});
    for (std::uint64_t tick = 3; tick <= 6; ++tick) {
        scene.Step(tick, 4096);
        EXPECT_EQ(scene.water.regional_work().visits.size(), 7u);
        EXPECT_EQ(WorkerCells(scene.water), 0u);
        EXPECT_EQ(jobs.get_runtime_stats().queue_depth, 1u);
    }
    const auto before = scene.Digest();
    gate.Release();
    jobs.shutdown();
    EXPECT_EQ(scene.Digest(), before);
    scene.Step(7, 4096);
    EXPECT_EQ(WorkerCells(scene.water), 0u);
}

TEST(RegionalWaterWorkers, NestedStepNeverDispatchesToAnotherPool) {
    JobSystem caller, target;
    caller.startup(1);
    target.startup(1);
    WorkerWaterScene scene(&target);
    TransactionMeshGate gate(target, scene.shield);
    std::exception_ptr failure;
    const auto handle = caller.dispatch_batch({[&] {
        try {
            scene.Step(1);
        } catch (...) {
            failure = std::current_exception();
        }
    }});
    caller.wait(handle);
    ASSERT_FALSE(failure);
    EXPECT_EQ(scene.water.regional_work().visits.size(), 64u);
    EXPECT_EQ(WorkerCells(scene.water), 0u);
    EXPECT_EQ(target.get_runtime_stats().queue_depth, 0u);
}

TEST(RegionalWaterWorkers, EvictedColumnLoadsOnCallingWorkerWhileTargetIoIsBusy) {
    LegacyWaterSave saved;
    const auto pond = saved.add({0, 0, 0});
    pond->set_water_authority();
    std::vector<std::string> errors;
    ASSERT_TRUE(saved.write(errors, true));

    JobSystem caller, target;
    caller.startup(1);
    target.startup(1);
    for (const bool from_io : {false, true}) {
        SCOPED_TRACE(from_io);
        SHIELD_WorldSystem shield(&target, nullptr, TerrainGenParams{}, 1337);
        WaterSystem water(&target, &shield);
        shield.SetWaterSystem(&water);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(4);
        water.SetHydrology(true, 1, 0);
        shield.set_durable_residency(true);
        shield.remember_durable_chunks({pond->get_coords()});
        // Fund just the saved column, independent of procedural waterfall sites.
        shield.debug_set_waterfall_crest_columns({pond->get_id()});
        std::thread::id reader;
        bool on_target_io = false;
        shield.set_durable_chunk_loader(
            [&](const IVec3& coords) {
                reader = std::this_thread::get_id();
                on_target_io = target.io_executor().is_current_worker();
                return Persistence::WorldSaveService::read_chunk(saved.path(), coords).chunk;
            },
            [](const std::string& error) { ADD_FAILURE() << error; });
        // A main-thread admission still uses the world's I/O executor.
        const auto original = shield.resolve_water_column(pond->get_coords());
        ASSERT_TRUE(original);
        ASSERT_TRUE(on_target_io);
        shield.release_clean_parked_chunks();
        ASSERT_TRUE(shield.snapshot_authoritative_chunks().empty());

        // Stand in for saves waiting on live ownership. Release both lanes even
        // on timeout so a queued read can finish and report the wrong thread.
        struct Blocker {
            std::promise<void> started;
            std::shared_future<void> release;
        };
        std::promise<void> release;
        const auto resume = release.get_future().share();
        for (std::size_t i = 0; i < IoExecutor::kWorkerCount; ++i) {
            const auto blocker = std::make_shared<Blocker>();
            blocker->release = resume;
            const auto started = blocker->started.get_future();
            ASSERT_TRUE(target.io_executor().try_dispatch(
                [](void* payload) {
                    auto& state = *static_cast<Blocker*>(payload);
                    state.started.set_value();
                    state.release.wait();
                },
                blocker,
                "busy-save"));
            ASSERT_EQ(started.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        }

        std::thread::id owner;
        using Step = std::packaged_task<void()>;
        const auto step = std::make_shared<Step>([&] {
            owner = std::this_thread::get_id();
            auto ledger = PlanningLedger({{0, 0}});
            entt::registry registry;
            std::vector<world::RegionWork> completed;
            water.UpdateRegionalFromSimulation(
                registry, {}, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
        });
        auto done = step->get_future();
        const auto run = +[](void* payload) {
            (*static_cast<Step*>(payload))();
        };
        ASSERT_TRUE(from_io ? caller.io_executor().try_dispatch(run, step, "nested-water")
                            : caller.try_dispatch(run, step, 1));
        const auto status = done.wait_for(std::chrono::seconds(5));
        release.set_value();
        ASSERT_NO_THROW(done.get());
        EXPECT_EQ(status, std::future_status::ready);
        EXPECT_EQ(reader, owner);
        EXPECT_FALSE(on_target_io);
        EXPECT_EQ(water.regional_work().visits, std::vector<ChunkID>{pond->get_id()});
        const auto restored = shield.snapshot_parked_chunks();
        ASSERT_EQ(restored.size(), 1u);
        EXPECT_NE(restored.front(), original);
        EXPECT_EQ(restored.front()->water_depth_mm, std::vector<std::int32_t>(16, 1001));
    }
}

TEST(RegionalWaterWorkers, InlineAndQueuedColumnReadsRejectInvalidRecords) {
    JobSystem caller, target;
    caller.startup(1);
    target.startup(1);
    const IVec3 coords(0);
    const auto misplaced = std::make_shared<Chunk>(IVec3(1, 0, 0));
    misplaced->heightmap_data.assign(17u * 17u, 0.0f);
    const auto incomplete = std::make_shared<Chunk>(coords);
    FillWater(*incomplete, 4);
    incomplete->set_water_authority();
    incomplete->water_bed_mm.clear();
    const auto check = [&](const char* label, const std::shared_ptr<Chunk>& record) {
        SCOPED_TRACE(label);
        for (const bool from_worker : {false, true}) {
            SCOPED_TRACE(from_worker);
            SHIELD_WorldSystem shield(&target, nullptr, TerrainGenParams{}, 1337);
            WaterSystem water(&target, &shield);
            shield.SetWaterSystem(&water);
            shield.set_durable_residency(true);
            shield.remember_durable_chunks({coords});
            bool on_caller = false;
            bool on_target_io = false;
            int faults = 0;
            shield.set_durable_chunk_loader(
                [&](const IVec3&) {
                    on_caller = caller.is_current_worker();
                    on_target_io = target.io_executor().is_current_worker();
                    return record;
                },
                [&](const std::string&) { ++faults; });
            bool refused = false;
            const auto inspect = [&] {
                refused = !shield.inspect_water_column(coords);
            };
            if (from_worker) {
                caller.wait(caller.dispatch_batch({inspect}));
            } else {
                inspect();
            }
            EXPECT_EQ(on_caller, from_worker);
            EXPECT_EQ(on_target_io, !from_worker);
            EXPECT_TRUE(refused);
            EXPECT_TRUE(shield.durable_read_failed());
            EXPECT_EQ(faults, 1);
            EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
        }
    };
    check("missing", nullptr);
    check("wrong column", misplaced);
    check("incomplete water", incomplete);
}

TEST(RegionalWaterWorkers, RefusedInteriorPreservesPublicationAndAllowsRetry) {
    JobSystem jobs;
    jobs.startup(1);
    ParallelWaterFieldSource source;
    WorkerWaterScene scene(&jobs);
    scene.Step(1);
    const auto prior_work = scene.water.regional_work();
    const auto prior_workers = WorkerCells(scene.water);
    const auto prior_completion = CompletionBytes(scene.completed);
    const auto prior_invalidations = scene.water.mesh_invalidations();
    const auto& schedule = scene.ledger.schedule(WorldClock(2));
    const auto registers = scene.ledger.encode();
    ASSERT_EQ(prior_work.visits.size(), scene.chunks.size());
    ASSERT_EQ(prior_work.visits.front(), scene.chunks.front()->get_id());
    auto& depth = scene.chunks.front()->water_depth_mm.back();
    const auto saved = depth;
    depth = std::numeric_limits<std::int32_t>::max();
    std::vector<std::string> bytes;
    for (const auto& chunk : scene.chunks) {
        bytes.push_back(TransactionBytes(*chunk));
    }
    // Let the owner claim the overflowing grid first. Hold the worker inside the
    // second grid while the owner passes the refusal and drains all other slots.
    TransactionMeshGate start(jobs, scene.shield);
    std::promise<void> claimed, last_owner_sample;
    const auto worker_ready = claimed.get_future();
    const auto owner_ready = last_owner_sample.get_future();
    std::latch release(1);
    std::size_t owner_samples = 0, worker_samples = 0;
    bool overlapped = false;
    source.on_sample = [&] {
        if (jobs.is_current_worker()) {
            if (++worker_samples == 1) {
                claimed.set_value();
                release.wait();
            }
        } else if (++owner_samples == 1) {
            start.Release();
            overlapped =
                worker_ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        } else if (owner_samples == (scene.chunks.size() - 1) * 256) {
            last_owner_sample.set_value();
        }
    };
    scene.weather.BindRegionalSession(source);
    auto step = std::async(std::launch::async, [&] {
        scene.water.UpdateRegional(scene.registry,
                                   scene.chunks,
                                   scene.ledger,
                                   schedule,
                                   scene.completed,
                                   WorkerWaterScene::kFullBudget);
    });
    const auto drained = owner_ready.wait_for(std::chrono::seconds(10));
    const auto blocked = step.wait_for(std::chrono::milliseconds(50));
    release.count_down();
    EXPECT_THROW(step.get(), std::invalid_argument);
    EXPECT_TRUE(overlapped);
    EXPECT_EQ(drained, std::future_status::ready);
    EXPECT_EQ(blocked, std::future_status::timeout);
    EXPECT_EQ(worker_samples, 256u);
    scene.weather.BindRegionalBackend({}, {});
    EXPECT_EQ(scene.ledger.encode(), registers);
    EXPECT_EQ(scene.water.regional_work(), prior_work);
    EXPECT_EQ(WorkerCells(scene.water), prior_workers);
    EXPECT_EQ(CompletionBytes(scene.completed), prior_completion);
    EXPECT_EQ(scene.water.mesh_invalidations(), prior_invalidations);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        EXPECT_EQ(TransactionBytes(*scene.chunks[i]), bytes[i]);
    }
    depth = saved;
    scene.water.UpdateRegional(scene.registry,
                               scene.chunks,
                               scene.ledger,
                               schedule,
                               scene.completed,
                               WorkerWaterScene::kFullBudget);
    EXPECT_GT(scene.completed.size(), prior_completion.size());
}

TEST(RegionalWaterWorkers, TimedWindowsMatchSerial) {
    const bool measure = Core::ReadEnvironment("LUMINUMBRA_REGIONAL_WATER_BENCH") == "1";
    const std::uint64_t ticks = measure ? 512 : 4;
    constexpr std::uint64_t warmup = 8;
    struct Window {
        std::uint64_t budget;
        std::size_t grids;
    };
    const auto windows =
        std::to_array<Window>({{4 * 576, 4}, {4096, 7}, {WorkerWaterScene::kFullBudget, 64}});
    for (const auto& [budget, grids] : windows) {
        SCOPED_TRACE(grids);
        std::optional<std::uint64_t> reference;
        for (const auto count : std::to_array<std::size_t>({0, 1, 4})) {
            SCOPED_TRACE(count);
            JobSystem jobs;
            if (count != 0) {
                jobs.startup(count);
            }
            WorkerWaterScene scene(count == 0 ? nullptr : &jobs, grids == 64);
            for (std::uint64_t tick = 1; tick <= warmup; ++tick) {
                scene.Step(tick, budget);
            }
            std::size_t worker_cells = 0, interior_cells = 0, owner_only_ticks = 0;
            const auto before = jobs.get_runtime_stats().worker_wake_permits;
            using Clock = std::chrono::steady_clock;
            Clock::duration elapsed{};
            for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
                if (grids == 4 && count != 0) {
                    // Measure the first dispatchable window from an idle pool.
                    const auto deadline = Clock::now() + std::chrono::seconds(5);
                    while (jobs.get_runtime_stats().sleeping_workers != count) {
                        ASSERT_LT(Clock::now(), deadline);
                        std::this_thread::yield();
                    }
                }
                const auto start = Clock::now();
                scene.Step(tick + warmup, budget);
                elapsed += Clock::now() - start;
                const auto visits = WorkerCells(scene.water);
                worker_cells += visits;
                if (visits == 0) {
                    ++owner_only_ticks;
                }
                interior_cells += scene.water.regional_work().visits.size() * 256;
            }
            const auto permits = jobs.get_runtime_stats().worker_wake_permits - before;
            EXPECT_EQ(interior_cells, ticks * grids * 256);
            EXPECT_LE(worker_cells, interior_cells);
            EXPECT_EQ(worker_cells % 256, 0u);
            if (grids == 4) {
                EXPECT_EQ(permits, count == 0 ? 0u : ticks);
            }
            const auto digest = scene.Digest();
            if (reference) {
                EXPECT_EQ(digest, *reference);
            } else {
                reference = digest;
            }
            if (measure) {
                const auto us = std::chrono::duration<double, std::micro>(elapsed).count();
                std::cout << "regional_water budget=" << budget << " workers=" << count
                          << " us_per_tick=" << us / static_cast<double>(ticks)
                          << " wake_permits=" << permits << " worker_visits=" << worker_cells / 256
                          << " owner_only_ticks=" << owner_only_ticks
                          << " worker_cells=" << worker_cells << " cells=" << interior_cells
                          << " digest=" << digest << '\n';
            }
        }
    }
}

TEST(RegionalWaterExecution, PublishesPlannedMassRegistersRevisionsAndOnlyParticipatingWork) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    water.SetSimResolution(8);
    water.SetRegionalScheduling(true);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    for (std::int32_t x = 2; x < 258; ++x) {
        ledger.mark_edited({x, 0}, WorldClock{});
    }
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 19}, {{1, 0}, 23}}));
    const std::vector chunks{TransactionChunk(0), TransactionChunk(1), TransactionChunk(32)};
    const RegionSchedule schedule = ExecutionSchedule(0, {{0, 0}, {1, 0}});
    const std::vector<Planning::Resident> residents{ResidentAt(0), ResidentAt(1), ResidentAt(32)};
    const auto plan =
        Planning::Build(residents, {}, ledger, schedule, {8, 2 * kPlanningCapacity, false});
    const auto before = Mass(*chunks[0]) + Mass(*chunks[1]) + Mass(*chunks[2]);
    std::vector<world::RegionWork> completed{{.key = {9, 0}, .entity_updates = 7}};
    entt::registry registry;
    water.UpdateRegional(registry, chunks, ledger, schedule, completed, 2 * kPlanningCapacity);
    EXPECT_EQ(Mass(*chunks[0]) + Mass(*chunks[1]) + Mass(*chunks[2]), before);
    EXPECT_EQ(water.regional_work().visits, plan.interiors);
    EXPECT_EQ(water.regional_work().residents_visited, chunks.size());
    EXPECT_EQ(water.regional_work().participants_visited, plan.participants.size());
    EXPECT_EQ(water.regional_work().total_cells, plan.total_cells);
    EXPECT_TRUE(water.dbg_mass_ok());
    EXPECT_EQ(water.cells_stepped_last_update(), plan.total_cells - plan.preparation_cells);
    for (const auto& patch : plan.regions) {
        EXPECT_EQ(ledger.records().at(patch.owner).water_cursor, patch.next_cursor);
        const auto debt = ledger.water_debts().find(patch.owner);
        EXPECT_EQ(debt == ledger.water_debts().end() ? 0 : debt->second, patch.debt);
    }
    for (const auto& chunk : chunks) {
        const bool selected =
            std::binary_search(plan.interiors.begin(), plan.interiors.end(), chunk->get_id());
        EXPECT_EQ(chunk->water_revision(), selected ? 1u : 0u);
        EXPECT_EQ(chunk->authority_hash_revision(), selected ? 1u : 0u);
        EXPECT_EQ(chunk->ticks_below_threshold, selected ? 1 : 0);
    }
    ASSERT_GE(completed.size(), 2u);
    EXPECT_EQ(completed.front().entity_updates, 7u);
    std::uint64_t cells = 0;
    for (std::size_t i = 1; i < completed.size(); ++i) {
        cells += completed[i].water_cells;
        EXPECT_EQ(completed[i].region_ticks, 1u);
    }
    EXPECT_EQ(cells, water.regional_work().water_cells);
    const auto bytes = ledger.encode();
    const auto published_work = water.regional_work();
    EXPECT_THROW(water.UpdateRegional(registry, chunks, ledger, schedule, completed),
                 std::invalid_argument);
    EXPECT_EQ(ledger.encode(), bytes);
    EXPECT_EQ(water.regional_work(), published_work);
}

TEST(RegionalWaterCadence, ReopenPreservesCursorDebtAndSealedMass) {
    namespace P = Luminumbra::Persistence;
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem uninterrupted(nullptr, &shield), reopened(nullptr, &shield);
    for (auto* water : {&uninterrupted, &reopened}) {
        water->SetSimResolution(8);
        water->SetRegionalScheduling(true);
    }
    auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}});
    ledger.acknowledge_world_clock(WorldClock(1));
    auto& frozen =
        const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records()).at({1, 0});
    frozen.state = RegionState::Frozen;
    frozen.wake_pending = false;
    frozen.cadence_shift = 1;
    frozen.cadence_phase = ActiveRegionLedger::phase({1, 0}, 1);
    frozen.frozen_at = 1;
    frozen.frozen_digest = 123;
    ledger.set_water_cursor({0, 0}, 1);
    ledger.set_water_cursor({1, 0}, 9);
    ASSERT_TRUE(ledger.set_water_debts(
        {{{0, 0}, 2 * world::water_share::kQ32 + 19}, {{1, 0}, 37}, {{2, 0}, 23}}));
    const std::vector chunks{TransactionChunk(0),
                             TransactionChunk(31, 2000),
                             TransactionChunk(32, 3000),
                             TransactionChunk(64, 4000)};
    WorldStreamingState live;
    for (const auto& chunk : chunks) {
        chunk->set_state(ChunkState::Idle);
        chunk->set_water_authority();
        live.insert_chunk(chunk);
    }
    // Nonuniform depth and carried momentum exercise strict integer water decode.
    chunks[1]->water_depth_mm[0] += 77;
    chunks[1]->water_edge_flux[0] = 7;
    const auto sealed_bytes = TransactionBytes(*chunks[2]);
    const auto total_mass =
        Mass(*chunks[0]) + Mass(*chunks[1]) + Mass(*chunks[2]) + Mass(*chunks[3]);
    entt::registry registry;
    // Tick 1 is already completed. Nine new opportunities, four 8x8 grids,
    // one funded window per opportunity.
    for (std::uint64_t tick = 2; tick <= 4; ++tick) {
        const auto schedule = ledger.schedule(WorldClock(tick));
        EXPECT_EQ(schedule.due, (std::vector<RegionKey>{{0, 0}, {2, 0}}));
        std::vector<world::RegionWork> completed;
        uninterrupted.UpdateRegional(
            registry, chunks, ledger, schedule, completed, kPlanningCapacity);
        EXPECT_GT(uninterrupted.regional_work().total_cells, 0u);
        EXPECT_LE(uninterrupted.regional_work().total_cells, kPlanningCapacity);
    }
    const TestSupport::ScopedTempFile directory{"water-cadence-continuation-", ".world"};
    const auto& save = directory.Path();
    P::WorldSaveService service;
    std::vector<std::string> errors;
    {
        P::WorldSaveService::SaveFactsScope facts(save);
        P::SaveTransaction transaction(save, 4, {}, &P::WorldSaveService::member_digest);
        ASSERT_TRUE(transaction.begin(&errors));
        ASSERT_TRUE(service.save_world(live, save, &errors));
        nlohmann::json metadata = {{"container_version", P::WorldSaveService::kContainerVersion},
                                   {"terrainGenerationRevision", 1},
                                   {"authorityRulesRevision", 27}};
        WorldClock(4).write_metadata(metadata);
        ASSERT_TRUE(P::WorldSaveService::save_metadata_and_active_regions(
            metadata.dump(), ledger, save, &errors));
        ASSERT_TRUE(P::WorldSaveService::finalize_indexed_envelope(save, &errors));
        ASSERT_TRUE(transaction.commit(&errors));
    }
    // Joined writers publish last_save on disk; the owner acknowledges only after commit.
    ledger.mark_saved(WorldClock(4));
    const auto ledger_bytes = ledger.encode();
    ASSERT_GE(ledger_bytes.size(), 6u);
    EXPECT_EQ(ledger_bytes.substr(0, 4), "ARL1");
    EXPECT_EQ(static_cast<unsigned char>(ledger_bytes[4]), 3u);
    EXPECT_EQ(static_cast<unsigned char>(ledger_bytes[5]), 0u);
    EXPECT_EQ(P::WorldSaveService::kContainerVersion, 2u);
    EXPECT_EQ(P::WorldSaveService::kIndexedMetadataVersion, 3u);
    WorldStreamingState restored;
    ActiveRegionLedger restored_ledger;
    ASSERT_TRUE(service.load_world(restored, save, errors, {}, nullptr, nullptr, nullptr, true))
        << ::testing::PrintToString(errors);
    ASSERT_TRUE(P::WorldSaveService::load_active_regions(restored_ledger, save, &errors));
    EXPECT_EQ(restored_ledger.encode(), ledger_bytes);
    for (const auto& [key, record] : ledger.records()) {
        EXPECT_EQ(record.last_save, 4u);
        EXPECT_EQ(restored_ledger.records().at(key).last_save, record.last_save);
    }
    const auto loaded_chunks = restored.snapshot_chunks();
    ASSERT_EQ(loaded_chunks.size(), chunks.size());
    const auto persistent_water = [](const Chunk& chunk) {
        return std::make_tuple(chunk.water_depth_mm,
                               chunk.water_bed_mm,
                               chunk.water_edge_flux,
                               chunk.water_level_data,
                               chunk.water_flow_data,
                               chunk.water_sim_terrain_height,
                               chunk.is_water_sleeping.load(),
                               chunk.ticks_below_threshold,
                               chunk.max_water_delta_last_tick);
    };
    const auto expect_same = [&] {
        EXPECT_EQ(restored_ledger.encode(), ledger.encode());
        std::int64_t mass = 0;
        for (const auto& chunk : chunks) {
            const auto loaded = restored.find_chunk(chunk->get_id());
            ASSERT_NE(loaded, nullptr);
            EXPECT_EQ(persistent_water(*loaded), persistent_water(*chunk));
            mass += Mass(*loaded);
        }
        EXPECT_EQ(mass, total_mass);
        EXPECT_EQ(TransactionBytes(*chunks[2]), sealed_bytes);
        EXPECT_EQ(ledger.records().at({1, 0}).water_cursor, 9u);
        EXPECT_EQ(ledger.water_debts().at({1, 0}), 37u);
    };
    ASSERT_NO_FATAL_FAILURE(expect_same());
    for (std::uint64_t tick = 5; tick <= 10; ++tick) {
        SCOPED_TRACE(tick);
        const auto schedule = ledger.schedule(WorldClock(tick));
        const auto loaded_schedule = restored_ledger.schedule(WorldClock(tick));
        EXPECT_EQ(loaded_schedule.due, schedule.due);
        EXPECT_EQ(loaded_schedule.digest, schedule.digest);
        std::vector<world::RegionWork> completed, loaded_completed;
        uninterrupted.UpdateRegional(
            registry, chunks, ledger, schedule, completed, kPlanningCapacity);
        reopened.UpdateRegional(registry,
                                loaded_chunks,
                                restored_ledger,
                                loaded_schedule,
                                loaded_completed,
                                kPlanningCapacity);
        EXPECT_EQ(reopened.regional_work(), uninterrupted.regional_work());
        EXPECT_EQ(CompletionBytes(loaded_completed), CompletionBytes(completed));
        EXPECT_LE(uninterrupted.regional_work().total_cells, kPlanningCapacity);
        ASSERT_NO_FATAL_FAILURE(expect_same());
    }
}

TEST(RegionalWaterExecution, LateOverflowPreservesPublishedSleepCompletionAndTelemetry) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    water.SetSimResolution(8);
    water.SetRegionalScheduling(true);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    const std::vector chunks{TransactionChunk(0), TransactionChunk(32)};
    chunks[0]->ticks_below_threshold = 118;
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    water.UpdateRegional(
        registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}, {1, 0}}), completed);
    static_cast<void>(ledger.schedule(WorldClock(1)));
    chunks[1]->water_depth_mm.assign(64, std::numeric_limits<std::int32_t>::max());
    water.SetHydrology(true, 1, 0);
    const auto a = TransactionBytes(*chunks[0]), b = TransactionBytes(*chunks[1]);
    const auto registers = ledger.encode();
    const auto work = water.regional_work();
    const auto completion = CompletionBytes(completed);
    const auto authority = shield.far_lod_authority_revision();
    const auto cells = water.cells_stepped_last_update();
    EXPECT_THROW(water.UpdateRegional(
                     registry, chunks, ledger, ExecutionSchedule(1, {{0, 0}, {1, 0}}), completed),
                 std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks[0]), a);
    EXPECT_EQ(TransactionBytes(*chunks[1]), b);
    EXPECT_EQ(ledger.encode(), registers);
    EXPECT_EQ(water.regional_work(), work);
    EXPECT_EQ(CompletionBytes(completed), completion);
    EXPECT_EQ(water.cells_stepped_last_update(), cells);
    EXPECT_EQ(water.dbg_last_source_mm(), work.source_mm);
    EXPECT_EQ(water.debug_source_injected_mm(), 0);
    EXPECT_EQ(shield.far_lod_authority_revision(), authority);
}

TEST(RegionalWaterExecution, CombinedCompletionCapacityRefusesBeforeWaterPublication) {
    ActiveRegionLedger probe;
    for (std::uint32_t index = 0; index + 1 < ActiveRegionLedger::kMaxRegions; ++index) {
        probe.mark_edited(
            {static_cast<std::int32_t>(index % 1024u), static_cast<std::int32_t>(index / 1024u)},
            WorldClock{});
    }
    ASSERT_EQ(probe.records().size(), ActiveRegionLedger::kMaxRegions - 1);
    ASSERT_TRUE(probe.set_water_debts({{{0, 0}, 19}}));
    probe.set_water_cursor({0, 0}, 7);
    std::vector<world::RegionWork> calibrated;
    // At most sixteen probes cover the extensions within one unused record slot.
    for (std::int32_t owner = 1; owner <= 16; ++owner) {
        calibrated.push_back({.key = {owner, 0}, .entity_updates = 7});
        if (!probe.prepare_energy_work({}, calibrated)) {
            calibrated.pop_back();
            break;
        }
    }
    ASSERT_EQ(calibrated.size(), 4u);
    ASSERT_TRUE(probe.prepare_energy_work({}, calibrated));
    auto combined = calibrated;
    combined.push_back({.key = {0, 0}, .region_ticks = 1, .water_cells = 64});
    ASSERT_FALSE(probe.prepare_energy_work({}, combined));
    auto ledger = std::move(probe);
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    water.SetSimResolution(8);
    water.SetRegionalScheduling(true);
    water.SetHydrology(true, 2, 0);
    const std::vector chunks{TransactionChunk(0)};
    chunks.front()->water_mesh_generated.store(true);
    chunks.front()->water_mesh_dirty_ticks = 14;
    const auto water_bytes = TransactionBytes(*chunks.front());
    const auto registers = ledger.encode();
    ASSERT_LE(ActiveRegionLedger::kMaxFileBytes - registers.size(), 115u);
    const auto work = water.regional_work();
    const auto cells = water.cells_stepped_last_update();
    const auto mesh = water.mesh_invalidations();
    const auto telemetry = [&water] {
        return std::make_tuple(water.dbg_last_source_mm(),
                               water.dbg_last_sink_mm(),
                               water.dbg_mass_ok(),
                               water.dbg_seam_wet_pairs(),
                               water.dbg_awake_water_chunks(),
                               water.dbg_cells_simmed(),
                               water.debug_sources_seen(),
                               water.debug_source_injected_mm());
    };
    const auto telemetry_before = telemetry();
    const auto completion = CompletionBytes(calibrated);
    entt::registry registry;
    const auto schedule = ExecutionSchedule(0, {{0, 0}});
    EXPECT_THROW(
        water.UpdateRegional(registry, chunks, ledger, schedule, calibrated, kPlanningCapacity),
        std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks.front()), water_bytes);
    EXPECT_EQ(ledger.encode(), registers);
    EXPECT_EQ(calibrated.size(), completion.size());
    EXPECT_EQ(CompletionBytes(calibrated), completion);
    EXPECT_EQ(water.mesh_invalidations(), mesh);
    EXPECT_EQ(water.regional_work(), work);
    EXPECT_EQ(water.cells_stepped_last_update(), cells);
    EXPECT_EQ(telemetry(), telemetry_before);

    // The same tick remains admissible after removing exactly one other owner.
    calibrated.pop_back();
    combined = calibrated;
    combined.push_back({.key = {0, 0}, .region_ticks = 1, .water_cells = 64});
    ASSERT_TRUE(ledger.prepare_energy_work({}, combined));
    ASSERT_NO_THROW(
        water.UpdateRegional(registry, chunks, ledger, schedule, calibrated, kPlanningCapacity));
    ASSERT_EQ(calibrated.size(), 4u);
    EXPECT_EQ(CompletionBytes(calibrated), CompletionBytes(combined));
    EXPECT_EQ(water.regional_work().participants_visited, 1u);
    EXPECT_EQ(water.regional_work().visits, std::vector<ChunkID>{chunks.front()->get_id()});
    EXPECT_EQ(ledger.water_debts().at({0, 0}), 19u);
    EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, 0u);
    EXPECT_NE(TransactionBytes(*chunks.front()), water_bytes);
    EXPECT_EQ(Mass(*chunks.front()), 64 * 1002);
    EXPECT_TRUE(water.mesh_invalidations().contains(chunks.front()->get_id()));
    EXPECT_TRUE(ledger.prepare_energy_work({}, calibrated));
}

TEST(RegionalWaterExecution, IsolatedSpringAdvancesBothCadencesOncePerTick) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    entt::registry registry;
    const auto spring = registry.create();
    registry.emplace<Components::TransformComponent>(
        spring, Components::TransformComponent{.position = Vec3(1.0f, 1.0f, 1.0f)});
    registry.emplace<Components::FlowingWaterSourceComponent>(
        spring, Components::FlowingWaterSourceComponent{.flow_rate = 1.0f});

    for (bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        WaterSystem water(nullptr, &shield);
        water.SetSimResolution(8);
        water.SetRegionalScheduling(regional);
        auto ledger = PlanningLedger({{0, 0}});
        const auto chunk = TransactionChunk(0, 0);
        chunk->water_mesh_generated.store(true);
        chunk->ticks_below_threshold = 119;
        chunk->is_water_sleeping.store(true);
        chunk->water_bed_mm.front() = 500;
        chunk->water_sim_terrain_height.front() = 0.5f;
        const std::vector chunks{chunk};
        const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> active{{chunk->get_id(), chunk}};
        for (int tick = 0; tick < 15; ++tick) {
            SCOPED_TRACE(tick);
            if (regional) {
                const auto now = static_cast<std::uint64_t>(tick);
                if (tick != 0)
                    static_cast<void>(ledger.schedule(WorldClock(now)));
                std::vector<world::RegionWork> completed;
                water.UpdateRegional(
                    registry, chunks, ledger, ExecutionSchedule(now, {{0, 0}}), completed);
            } else {
                water.update(registry, active);
            }
            ASSERT_EQ(Mass(*chunk), 8 * (tick + 1));
            ASSERT_EQ(chunk->water_depth_mm.front(), Mass(*chunk));
            EXPECT_FLOAT_EQ(chunk->max_water_delta_last_tick, 0.008f);
            EXPECT_EQ(chunk->ticks_below_threshold, 0);
            EXPECT_FALSE(chunk->is_water_sleeping.load());
            EXPECT_EQ(chunk->water_mesh_dirty_ticks, (tick + 1) % 15);
            EXPECT_EQ(chunk->water_mesh_generated.load(), tick < 14);
            EXPECT_EQ(chunk->water_mesh_invalidation_version, tick < 14 ? 0u : 1u);
            EXPECT_EQ(water.mesh_invalidations().contains(chunk->get_id()), tick == 14);
        }
    }
}

TEST(RegionalWaterExecution, PhysicalSourcesPublishOnceAndOverflowDiscardsInjection) {
    for (const bool overflow : {false, true}) {
        SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
        WaterSystem water(nullptr, &shield);
        water.SetSimResolution(8);
        water.SetRegionalScheduling(true);
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{
            TransactionChunk(0, overflow ? std::numeric_limits<std::int32_t>::max() : 1000)};
        chunks[0]->is_water_sleeping.store(true);
        entt::registry registry;
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(
            entity, Components::TransformComponent{.position = Vec3(1.0f, 100.0f, 1.0f)});
        registry.emplace<Components::FlowingWaterSourceComponent>(
            entity, Components::FlowingWaterSourceComponent{.flow_rate = 1.0f});
        std::vector<world::RegionWork> completed;
        const auto before = TransactionBytes(*chunks[0]);
        const auto mass = Mass(*chunks[0]);
        const RegionSchedule schedule = ExecutionSchedule(0, {{0, 0}});
        if (overflow) {
            EXPECT_THROW(water.UpdateRegional(registry, chunks, ledger, schedule, completed),
                         std::invalid_argument);
            EXPECT_EQ(TransactionBytes(*chunks[0]), before);
            EXPECT_TRUE(completed.empty());
            EXPECT_EQ(water.debug_sources_seen(), 0);
            EXPECT_EQ(water.debug_source_injected_mm(), 0);
        } else {
            water.UpdateRegional(registry, chunks, ledger, schedule, completed);
            EXPECT_EQ(Mass(*chunks[0]) - mass, 8);
            EXPECT_EQ(water.debug_sources_seen(), 1);
            EXPECT_EQ(water.debug_source_injected_mm(), 8);
            EXPECT_EQ(water.dbg_last_source_mm(), 8);
            EXPECT_THROW(water.UpdateRegional(registry, chunks, ledger, schedule, completed),
                         std::invalid_argument);
            EXPECT_EQ(Mass(*chunks[0]) - mass, 8);
            static_cast<void>(ledger.schedule(WorldClock(1)));
            water.UpdateRegional(
                registry, chunks, ledger, ExecutionSchedule(1, {{0, 0}}), completed);
            EXPECT_EQ(Mass(*chunks[0]) - mass, 16);
            EXPECT_EQ(water.debug_sources_seen(), 2);
            EXPECT_EQ(water.debug_source_injected_mm(), 16);
        }
    }
}

TEST(RegionalWaterExecution, GeneratedRiverDepthMatchesDirectPreparedAndRegionalSeeds) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.base_amplitude = 3.0f;
    params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.rivers_enabled = true;
    // A broad course keeps every sampled cell inside a river, above sea level.
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    params.river_depth = 4.0f;
    params.river_max_carve = 10.0f;
    params.hydro_enabled = true;
    params.hydro_iterations = 1;
    params.lakes_enabled = true;
    params.lake_threshold = 2.0f; // No lake; retain the prepared-input shipping path.
    for (const int resolution : {2, 4, 8, 16, 32}) {
        SCOPED_TRACE(resolution);
        SHIELD_WorldSystem shield(nullptr, nullptr, params, 777);
        const std::vector chunks{std::make_shared<Chunk>(IVec3(0, 0, 0))};
        auto ledger = PlanningLedger({{0, 0}});
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        if (resolution >= 4) {
            stage.PrepareGrid(chunks[0]->get_id(), shield, resolution);
        }
        // The legacy session supports 2..16; regional authority supports 4..32.
        WaterSystem water(nullptr, &shield);
        Chunk canonical({0, 0, 0});
        water.SetSimResolution(16);
        water.InitializeGeneratedWater(canonical);
        std::vector<std::int32_t> expected_depths(
            static_cast<std::size_t>(resolution * resolution));
        ASSERT_TRUE(ResampleWaterDepths(canonical.water_depth_mm, 16, expected_depths, resolution));
        Chunk direct({0, 0, 0});
        HighWaterSeedInputs inputs;
        if (resolution <= 16) {
            water.SetSimResolution(resolution);
            water.InitializeGeneratedWater(direct);
            const auto sampling_scope = shield.acquire_worldgen_sample_scope();
            ComputeWaterSeedInputs(inputs, {0, 0, 0}, resolution, shield);
            ASSERT_TRUE(inputs.ready_for(resolution));
        }
        const auto* regional = stage.staged(chunks[0]->get_id());
        ASSERT_NE(regional, nullptr);
        for (int z = 0; z < resolution; ++z) {
            for (int x = 0; x < resolution; ++x) {
                const float wx =
                    (static_cast<float>(x) + 0.5f) * (16.0f / static_cast<float>(resolution));
                const float wz =
                    (static_cast<float>(z) + 0.5f) * (16.0f / static_cast<float>(resolution));
                const float bed = shield.GetTerrainHeightAt(wx, wz);
                const auto cell = static_cast<std::size_t>(z * resolution + x);
                const auto expected = expected_depths[cell];
                ASSERT_GT(bed, SEA_LEVEL);
                ASSERT_GT(expected, 20);
                if (resolution >= 4) {
                    EXPECT_EQ(regional->water_depth_mm[cell], expected);
                }
                if (resolution <= 16) {
                    EXPECT_EQ(direct.water_depth_mm[cell], expected);
                    EXPECT_EQ(inputs.rest[cell], direct.water_rest_level[cell]);
                    EXPECT_EQ(inputs.terrain[cell], direct.water_sim_terrain_height[cell]);
                    if (resolution == 16) {
                        const float generated =
                            params.river_depth * shield.RiverInfluenceAt(wx, wz);
                        EXPECT_NEAR(expected,
                                    static_cast<std::int32_t>(std::round(generated * 1000.0f)),
                                    1);
                        const auto prepared_depth = static_cast<std::int32_t>(std::round(
                            static_cast<double>(inputs.rest[cell] - inputs.terrain[cell]) *
                            1000.0));
                        EXPECT_EQ(prepared_depth, direct.water_depth_mm[cell]);
                    }
                    if (resolution >= 4) {
                        EXPECT_EQ(regional->water_depth_mm[cell], direct.water_depth_mm[cell]);
                        EXPECT_EQ(regional->water_bed_mm[cell], direct.water_bed_mm[cell]);
                    }
                }
            }
        }
        if (resolution >= 4) {
            stage.Publish(&shield);
            // A saved/drained crest stays dry: preparation never seeds an existing grid.
            chunks[0]->water_depth_mm.assign(chunks[0]->water_depth_mm.size(), 0);
            const auto bed_before = chunks[0]->water_bed_mm;
            Planning::Transaction restored;
            restored.Begin(ledger, 0, chunks, {});
            restored.PrepareGrid(chunks[0]->get_id(), shield, resolution == 32 ? 16 : 32);
            restored.Publish(&shield);
            EXPECT_EQ(Mass(*chunks[0]), 0);
            EXPECT_FALSE(bed_before.empty());
        }
    }
}

TEST(RegionalWaterExecution, RepeatedPreparationAndGeneratedInitializationPreserveEditedVolume) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    SHIELD_WorldSystem shield(nullptr, nullptr, params, 777);
    WaterSystem water(nullptr, &shield);
    for (const int resolution : {8, 16}) {
        SCOPED_TRACE(resolution);
        water.SetSimResolution(resolution);
        auto ledger = PlanningLedger({{0, 0}});
        const auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
        const std::vector chunks{chunk};
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        stage.PrepareGrid(chunk->get_id(), shield, resolution);
        const auto* grid = stage.staged(chunk->get_id());
        ASSERT_NE(grid, nullptr);
        ASSERT_GT(Mass(*grid), 0);
        const auto seeded = TransactionBytes(*grid);
        stage.PrepareGrid(chunk->get_id(), shield, resolution);
        EXPECT_EQ(TransactionBytes(*grid), seeded);
        stage.Publish(&shield);

        // A pit edit and partial drain must survive either initialization entry.
        const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> owners{{chunk->get_id(), chunk}};
        ASSERT_GT(water.EditTerrainBed({8.0f, 0.0f, 8.0f}, -4000, 12.0f, &owners), 0);
        for (auto& depth : chunk->water_depth_mm) {
            depth /= 2;
        }
        const auto edited = TransactionBytes(*chunk);
        Planning::Transaction prepared;
        prepared.Begin(ledger, 0, chunks, {});
        prepared.PrepareGrid(chunk->get_id(), shield, resolution);
        prepared.Publish(&shield);
        EXPECT_EQ(TransactionBytes(*chunk), edited);
        water.InitializeGeneratedWater(*chunk);
        EXPECT_EQ(TransactionBytes(*chunk), edited);

        // Zero is also an initialized finite volume, never a request to refill.
        std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 0);
        const auto drained = TransactionBytes(*chunk);
        water.InitializeGeneratedWater(*chunk);
        EXPECT_EQ(TransactionBytes(*chunk), drained);
    }
}

TEST(RegionalWaterExecution, EditedRiverBedsSkipGeneratedRemapAtEveryResolution) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.rivers_enabled = true;
    params.river_frequency = 0.09f;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    SHIELD_WorldSystem shield(nullptr, nullptr, params, 777);
    WaterSystem water(nullptr, &shield);
    for (const int resolution : {4, 8, 16, 32}) {
        SCOPED_TRACE(resolution);
        for (const std::size_t heightmap_size : {0u, 1u, 288u, 289u, 290u}) {
            SCOPED_TRACE(heightmap_size);
            for (const float height : {-100.0f, 10000.0f}) {
                SCOPED_TRACE(height);
                auto ledger = PlanningLedger({{0, 0}});
                const auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
                chunk->mark_sdf_loaded_or_edited();
                chunk->current_lod.store(2);
                chunk->heightmap_data.assign(heightmap_size, height);
                if (heightmap_size == 289u) {
                    for (int z = 0; z < 17; ++z) {
                        for (int x = 0; x < 17; ++x) {
                            chunk->heightmap_data[static_cast<std::size_t>(z * 17 + x)] +=
                                static_cast<float>(x) * 0.25f + static_cast<float>(z) * 0.5f;
                        }
                    }
                }
                const std::vector chunks{chunk};
                const auto before = TransactionBytes(*chunk);
                Planning::Transaction stage;
                stage.Begin(ledger, 0, chunks, {});
                stage.PrepareGrid(chunk->get_id(), shield, resolution);
                EXPECT_EQ(TransactionBytes(*chunk), before);
                stage.Publish(&shield);
                for (int z = 0; z < resolution; ++z) {
                    for (int x = 0; x < resolution; ++x) {
                        const float wx = (static_cast<float>(x) + 0.5f) *
                                         (16.0f / static_cast<float>(resolution));
                        const float wz = (static_cast<float>(z) + 0.5f) *
                                         (16.0f / static_cast<float>(resolution));
                        const float bed = heightmap_size == 289u
                                              ? height + wx * 0.25f + wz * 0.5f
                                              : shield.GetTerrainHeightAt(wx, wz);
                        const auto cell = static_cast<std::size_t>(z * resolution + x);
                        const auto expected = std::max<std::int32_t>(
                            0,
                            static_cast<std::int32_t>(std::round(
                                static_cast<double>(shield.WaterLevelAt(wx, wz) - bed) * 1000.0)));
                        EXPECT_EQ(chunk->water_bed_mm[cell],
                                  static_cast<std::int32_t>(std::round(bed * 1000.0f)));
                        EXPECT_EQ(chunk->water_depth_mm[cell], expected);
                    }
                }
                if (resolution <= 16) {
                    water.SetSimResolution(resolution);
                    Chunk direct({0, 0, 0});
                    direct.mark_sdf_loaded_or_edited();
                    direct.heightmap_data = chunk->heightmap_data;
                    water.InitializeGeneratedWater(direct);
                    EXPECT_EQ(direct.water_bed_mm, chunk->water_bed_mm);
                    EXPECT_EQ(direct.water_depth_mm, chunk->water_depth_mm);
                }
            }
        }
    }
}

TEST(RegionalWaterExecution, GridPreparationConservesDepthVolumeAndAccountsQuantisation) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const int resolution : {4, 8, 16, 32}) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0, 1000, 8)};
        chunks[0]->water_depth_mm.front() = 2000;
        chunks[0]->water_bed_mm.back() = -7000;
        const auto before = TransactionBytes(*chunks[0]);
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        stage.PrepareGrid(chunks[0]->get_id(), shield, resolution);
        const auto* grid = stage.staged(chunks[0]->get_id());
        ASSERT_NE(grid, nullptr);
        EXPECT_EQ(grid->water_depth_mm.front(), resolution == 4 ? 1250 : 2000);
        EXPECT_EQ(Mass(*grid) * 64, Mass(*chunks[0]) * resolution * resolution);
        EXPECT_EQ(grid->water_bed_mm.back(), -7000);
        EXPECT_EQ(grid->water_depth_mm.size(), static_cast<std::size_t>(resolution * resolution));
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        stage.Publish(&shield);
        EXPECT_EQ(chunks[0]->current_water_resolution.load(), resolution);
    }
    WaterSystem water(nullptr, &shield);
    water.SetSimResolution(8);
    water.SetRegionalScheduling(true);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{std::make_shared<Chunk>(IVec3(0, 0, 0)), TransactionChunk(2, 1000, 4)};
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    water.UpdateRegional(registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
    EXPECT_EQ(water.regional_work().preparation_cells, 128u);
    EXPECT_EQ(water.regional_work().volume_before_qmm +
                  water.regional_work().preparation_volume_qmm +
                  water.regional_work().source_volume_qmm,
              water.regional_work().volume_after_qmm + water.regional_work().sink_volume_qmm);
    for (const auto& chunk : chunks) {
        EXPECT_TRUE(chunk->has_complete_water_state());
    }
}

TEST(RegionalWaterExecution, MeshInvalidationsPublishWithWaterAndRefusalRetainsExistingWork) {
    // Calm, below the interval, at the interval, resized, and newly initialized grids.
    for (int mode = 0; mode < 5; ++mode) {
        for (const bool refuse : {false, true}) {
            SCOPED_TRACE(mode);
            SCOPED_TRACE(refuse);
            SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
            WaterSystem water(nullptr, &shield);
            water.SetSimResolution(8);
            water.SetRegionalScheduling(true);
            water.SetHydrology(true, mode == 0 ? 0 : 3, 0);
            auto ledger = PlanningLedger({{0, 0}});
            auto first = mode == 4 ? std::make_shared<Chunk>(IVec3(0, 0, 0))
                                   : TransactionChunk(0, 1000, mode == 3 ? 4 : 8);
            first->water_mesh_generated.store(true);
            first->water_mesh_dirty_ticks = mode == 2 ? 14 : 0;
            const std::vector chunks{
                first,
                TransactionChunk(2, refuse ? std::numeric_limits<std::int32_t>::max() : 1000)};
            chunks[1]->water_mesh_dirty_ticks = 14;
            if (refuse && mode == 0) {
                chunks[1]->water_bed_mm.assign(64, std::numeric_limits<std::int32_t>::min());
            }
            // Keep unrelated work and an already queued participant through both outcomes.
            const auto unrelated = Chunk::calculate_id({100, 0, 0});
            water.retain_mesh_invalidation(unrelated);
            water.retain_mesh_invalidation(chunks[1]->get_id());
            const auto invalidations = water.mesh_invalidations();
            const auto before_first = TransactionBytes(*first);
            const auto before_second = TransactionBytes(*chunks[1]);
            const auto registers = ledger.encode();
            entt::registry registry;
            std::vector<world::RegionWork> completed;
            if (refuse) {
                EXPECT_THROW(
                    water.UpdateRegional(
                        registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                    std::invalid_argument);
                EXPECT_EQ(TransactionBytes(*first), before_first);
                EXPECT_EQ(TransactionBytes(*chunks[1]), before_second);
                EXPECT_EQ(ledger.encode(), registers);
                EXPECT_TRUE(completed.empty());
                EXPECT_EQ(water.mesh_invalidations(), invalidations);
            } else {
                water.UpdateRegional(
                    registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
                EXPECT_EQ(water.regional_work().participants_visited, chunks.size());
                EXPECT_EQ(water.mesh_invalidations().contains(first->get_id()), mode >= 2);
                EXPECT_TRUE(water.mesh_invalidations().contains(unrelated));
                EXPECT_TRUE(water.mesh_invalidations().contains(chunks[1]->get_id()));
                EXPECT_EQ(water.mesh_invalidations().size(), mode >= 2 ? 3u : 2u);
                EXPECT_EQ(first->water_mesh_generated.load(), mode < 2);
            }
        }
    }
}

TEST(RegionalWaterTransaction, MeshInvalidationsSurviveFurtherStepsButNotRefusalOrRollback) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (int outcome = 0; outcome < 4; ++outcome) {
        SCOPED_TRACE(outcome);
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0)};
        chunks[0]->water_mesh_generated.store(true);
        chunks[0]->water_mesh_dirty_ticks = 14;
        std::unordered_set<ChunkID> invalidations{Chunk::calculate_id({100, 0, 0})};
        const auto before_invalidations = invalidations;
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        ASSERT_TRUE(
            stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 3}).water_mesh_invalidated);
        ASSERT_FALSE(stage.StepInterior(chunks[0]->get_id(), shield, {}).water_mesh_invalidated);
        stage.PrepareGrid(chunks[0]->get_id(), shield, 8);
        if (outcome == 0) {
            stage.Rollback();
        } else if (outcome == 1) {
            chunks[0]->mark_water_state_dirty();
        } else if (outcome == 2) {
            static_cast<void>(ledger.schedule(WorldClock(1)));
        } else {
            stage.Publish(nullptr, &invalidations);
            EXPECT_TRUE(invalidations.contains(chunks[0]->get_id()));
            EXPECT_TRUE(invalidations.contains(Chunk::calculate_id({100, 0, 0})));
            EXPECT_EQ(invalidations.size(), 2u);
            EXPECT_FALSE(chunks[0]->water_mesh_generated.load());
            EXPECT_FALSE(stage.pending());
            continue;
        }
        const auto before = TransactionBytes(*chunks[0]);
        EXPECT_THROW(stage.Publish(&shield, &invalidations), std::invalid_argument);
        EXPECT_EQ(invalidations, before_invalidations);
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        EXPECT_FALSE(stage.pending());
    }
}

TEST(RegionalWaterExecution, SleepAndAuthorityIndexAdvanceOnlyOnPublishedInteriors) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    water.SetSimResolution(8);
    water.SetRegionalScheduling(true);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0)};
    chunks[0]->ticks_below_threshold = 119;
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    water.UpdateRegional(registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
    EXPECT_TRUE(chunks[0]->is_water_sleeping.load());
    EXPECT_EQ(chunks[0]->ticks_below_threshold, 120);
    EXPECT_EQ(shield.far_lod_authority_revision(), 1u);
    EXPECT_EQ(shield.far_lod_region_authority_revision(0, 0), 1u);
    EXPECT_EQ(shield.far_lod_region_authority_revision(-1, -1), 1u);
    EXPECT_EQ(shield.far_lod_region_authority_revision(9, 9), 0u);
    static_cast<void>(ledger.schedule(WorldClock(1)));
    water.UpdateRegional(registry, chunks, ledger, ExecutionSchedule(1, {{0, 0}}), completed);
    EXPECT_TRUE(water.regional_work().visits.empty());
    EXPECT_EQ(chunks[0]->water_revision(), 1u);
    EXPECT_EQ(shield.far_lod_authority_revision(), 1u);
}

TEST(RegionalWaterExecution, DisabledEntryPointLeavesLegacyFixturesByteIdentical) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem implicit(nullptr, &shield), explicit_off(nullptr, &shield);
    explicit_off.SetRegionalScheduling(false);
    implicit.SetSimResolution(8);
    explicit_off.SetSimResolution(8);
    const auto a = TransactionChunk(0), b = TransactionChunk(0);
    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> left{{a->get_id(), a}},
        right{{b->get_id(), b}};
    entt::registry registry;
    auto ledger = PlanningLedger({{0, 0}});
    std::vector<world::RegionWork> completed;
    const std::vector resident{a};
    const auto before = TransactionBytes(*a);
    const auto registers = ledger.encode();
    implicit.UpdateRegional(registry, resident, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
    EXPECT_EQ(TransactionBytes(*a), before);
    EXPECT_EQ(ledger.encode(), registers);
    EXPECT_TRUE(completed.empty());
    for (int tick = 0; tick < 3; ++tick) {
        implicit.update(registry, left);
        explicit_off.update(registry, right);
        EXPECT_EQ(TransactionBytes(*a), TransactionBytes(*b));
    }
}
} // namespace

namespace {
void CheckBorderOnlyExecution(bool is_x, bool overflow) {
    SCOPED_TRACE(is_x);
    SCOPED_TRACE(overflow);
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(8);
    const RegionKey other_owner = is_x ? RegionKey{1, 0} : RegionKey{0, 1};
    auto ledger = PlanningLedger({{0, 0}, other_owner});
    // Both owners must be due for the seam. Three windows fund the border
    // and one interior; saved credit makes that interior belong to {0,0}.
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, world::water_share::kQ32}}));
    const auto schedule = ExecutionSchedule(0, {{0, 0}, other_owner});
    constexpr auto budget = 3 * kPlanningCapacity;
    auto a = TransactionChunk(31, overflow ? std::numeric_limits<std::int32_t>::max() : 2000);
    auto b = TransactionChunk(32, overflow ? std::numeric_limits<std::int32_t>::max() : 1000);
    if (!is_x) {
        a = TransactionChunkAt({0, 0, 31},
                               overflow ? std::numeric_limits<std::int32_t>::max() : 2000);
        b = TransactionChunkAt({0, 0, 32},
                               overflow ? std::numeric_limits<std::int32_t>::max() : 1000);
    }
    if (overflow) {
        a->water_bed_mm.assign(64, std::numeric_limits<std::int32_t>::max());
        b->water_bed_mm.assign(64, 1);
    }
    const std::vector chunks{b, a};
    const std::vector<Planning::Resident> residents{{.id = b->get_id()}, {.id = a->get_id()}};
    const auto plan = Planning::Build(residents, {}, ledger, schedule, {8, budget, false});
    ASSERT_EQ(plan.border_windows, 2u);
    ASSERT_EQ(plan.interiors, std::vector<ChunkID>{a->get_id()});
    ASSERT_EQ(plan.faces.size(), 1u);
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    const auto before_a = TransactionBytes(*a), before_b = TransactionBytes(*b);
    const auto registers = ledger.encode();
    const auto mass = Mass(*a) + Mass(*b);
    if (overflow) {
        // Prove this input reaches a late seam refusal after a valid interior.
        Planning::Transaction probe;
        probe.Begin(ledger, 0, chunks, plan.regions);
        ASSERT_TRUE(probe.StepInterior(a->get_id(), shield, {}).applied);
        EXPECT_THROW(probe.StepFace(a->get_id(), b->get_id(), is_x), std::invalid_argument);
        EXPECT_THROW(water.UpdateRegional(registry, chunks, ledger, schedule, completed, budget),
                     std::invalid_argument);
        EXPECT_EQ(TransactionBytes(*a), before_a);
        EXPECT_EQ(TransactionBytes(*b), before_b);
        EXPECT_EQ(ledger.encode(), registers);
        EXPECT_TRUE(completed.empty());
        EXPECT_EQ(shield.far_lod_authority_revision(), 0u);
    } else {
        // The border-only endpoint is one seam change short of its remesh interval.
        b->water_mesh_generated.store(true);
        b->water_mesh_dirty_ticks = 14;
        water.UpdateRegional(registry, chunks, ledger, schedule, completed, budget);
        EXPECT_EQ(Mass(*a) + Mass(*b), mass);
        EXPECT_FALSE(b->water_mesh_generated.load());
        EXPECT_EQ(b->water_mesh_dirty_ticks, 0);
        EXPECT_TRUE(water.mesh_invalidations().contains(b->get_id()));
        EXPECT_EQ(water.regional_work().border_windows, 2u);
        EXPECT_EQ(water.regional_work().water_cells, 80u);
        EXPECT_EQ(a->ticks_below_threshold, 1);
        EXPECT_EQ(b->ticks_below_threshold, 0);
        EXPECT_EQ(a->water_revision(), 1u);
        EXPECT_EQ(b->water_revision(), 1u);
        ASSERT_EQ(completed.size(), 2u);
        EXPECT_EQ(completed[0].water_cells, 72u);
        EXPECT_EQ(completed[1].water_cells, 8u);
    }
}

TEST(RegionalWaterExecution, BorderOnlyWorkConservesMassAndLateSeamRefusalRollsBackBothAxes) {
    for (const bool is_x : {false, true}) {
        for (const bool overflow : {false, true}) {
            CheckBorderOnlyExecution(is_x, overflow);
        }
    }
}

TEST(RegionalWaterExecution, InvalidExecutionInputsPreserveAllPublishedOutputs) {
    for (int fault = 0; fault < 8; ++fault) {
        SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
        WaterSystem water(nullptr, fault == 5 ? nullptr : &shield);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(8);
        auto ledger = PlanningLedger({{0, 0}});
        std::vector chunks{TransactionChunk(0)};
        auto schedule = ExecutionSchedule(0, {{0, 0}});
        if (fault == 0) {
            chunks.push_back(nullptr);
        } else if (fault == 1) {
            chunks.push_back(chunks.front());
        } else if (fault == 2) {
            water.SetHydrology(true, -1, 0);
        } else if (fault == 3) {
            schedule.tick = 1;
        } else if (fault == 4) {
            chunks[0]->water_flow_data.clear();
        } else if (fault == 7) {
            water.SetSimResolution(2);
        }
        const auto before = TransactionBytes(*chunks[0]);
        const auto registers = ledger.encode();
        entt::registry registry;
        if (fault == 6) {
            const auto entity = registry.create();
            registry.emplace<Components::TransformComponent>(entity);
            registry.emplace<Components::FlowingWaterSourceComponent>(
                entity, Components::FlowingWaterSourceComponent{.flow_rate = -1.0f});
        }
        std::vector<world::RegionWork> completed{{.key = {0, 0}, .page_updates = 2}};
        const auto completion = CompletionBytes(completed);
        const auto work = water.regional_work();
        EXPECT_THROW(water.UpdateRegional(registry, chunks, ledger, schedule, completed),
                     std::invalid_argument);
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        EXPECT_EQ(ledger.encode(), registers);
        EXPECT_EQ(CompletionBytes(completed), completion);
        EXPECT_EQ(water.regional_work(), work);
    }
}

TEST(RegionalWaterExecution, EmptyZeroBudgetAndPausedCallsDoNotPublishWork) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    WaterSystem water(nullptr, &shield);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(8);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0)};
    const auto before = TransactionBytes(*chunks[0]);
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    water.SetBootPaused(true);
    water.UpdateRegional(registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    water.SetBootPaused(false);
    water.UpdateRegional(registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed, 0);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    EXPECT_TRUE(completed.empty());
    EXPECT_EQ(water.cells_stepped_last_update(), 0u);
    static_cast<void>(ledger.schedule(WorldClock(1)));
    water.UpdateRegional(registry, {}, ledger, ExecutionSchedule(1, {}), completed);
    EXPECT_TRUE(water.regional_work().visits.empty());
    EXPECT_EQ(water.regional_work().participants_visited, 0u);
}

TEST(RegionalWaterExecution, InvalidPreparationAndInjectionAbortPrivateStorage) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (int fault = 0; fault < 5; ++fault) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0)};
        const auto before = TransactionBytes(*chunks[0]);
        Planning::Transaction stage;
        stage.Begin(ledger, 0, chunks, {});
        if (fault == 0) {
            EXPECT_THROW(stage.PrepareGrid(chunks[0]->get_id(), shield, 3), std::invalid_argument);
        } else if (fault == 1) {
            EXPECT_THROW(stage.PrepareGrid(Chunk::calculate_id({1, 0, 0}), shield, 8),
                         std::invalid_argument);
        } else if (fault == 2) {
            EXPECT_THROW(stage.Inject({chunks[0]->get_id(), 64, 1}), std::invalid_argument);
        } else if (fault == 3) {
            EXPECT_THROW(stage.Inject({chunks[0]->get_id(), 0, -1}), std::invalid_argument);
        } else {
            EXPECT_THROW(stage.FinishInterior(Chunk::calculate_id({1, 0, 0})),
                         std::invalid_argument);
        }
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    }
}
} // namespace

namespace {
TEST(RegionalWaterExecution, AuthorityPreparationCanBeDiscardedAndRetainsUnrelatedIndexNodes) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    const Persistence::WorldSaveService::SaveOwnership ownership;
    shield.notify_far_lod_authority_changed({100, 0, 100});
    const auto revision = shield.far_lod_authority_revision();
    const auto unrelated = shield.far_lod_region_authority_revision(3, 3);
    ASSERT_EQ(unrelated, revision);
    const auto chunk = TransactionChunk(0);
    const std::array<Chunk*, 2> invalid{chunk.get(), nullptr};
    EXPECT_THROW(shield.prepare_water_authority_publication(invalid), std::invalid_argument);
    EXPECT_EQ(shield.far_lod_authority_revision(), revision);
    EXPECT_EQ(shield.far_lod_region_authority_revision(0, 0), 0u);
    {
        const std::array valid{chunk.get()};
        auto prepared = shield.prepare_water_authority_publication(valid);
        EXPECT_EQ(shield.far_lod_authority_revision(), revision);
        EXPECT_FALSE(prepared.revisions.empty());
    }
    EXPECT_EQ(shield.far_lod_region_authority_revision(0, 0), 0u);
    auto ledger = PlanningLedger({{0, 0}});
    Planning::Transaction stage;
    const std::array chunks{chunk};
    stage.Begin(ledger, 0, chunks, {});
    ASSERT_TRUE(stage.StepInterior(chunk->get_id(), shield, {.rain_mm = 1}).applied);
    stage.Publish(&shield);
    EXPECT_EQ(shield.far_lod_region_authority_revision(0, 0), revision + 1);
    EXPECT_EQ(shield.far_lod_region_authority_revision(3, 3), unrelated);
}
} // namespace

namespace {
TEST(RegionalWaterExecution, LatchedDurableReadFailureRefusesWithoutPublishing) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    shield.set_durable_residency(true);
    shield.set_durable_chunk_loader([](const IVec3&) -> std::shared_ptr<Chunk> { return {}; }, {});
    shield.remember_durable_chunks({{1, 0, 0}});
    WaterSystem water(nullptr, &shield);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(8);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0)};
    const auto before = TransactionBytes(*chunks[0]);
    const auto registers = ledger.encode();
    Planning::Transaction stage;
    stage.Begin(ledger, 0, chunks, {});
    ASSERT_TRUE(stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 1}).applied);
    ASSERT_TRUE(shield.restore_authoritative_chunk({1, 0, 0}));
    ASSERT_TRUE(shield.durable_read_failed());
    EXPECT_THROW(stage.Publish(&shield), std::invalid_argument);
    EXPECT_FALSE(stage.pending());
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    EXPECT_THROW(
        water.UpdateRegional(registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
        std::invalid_argument);
    EXPECT_EQ(TransactionBytes(*chunks[0]), before);
    EXPECT_EQ(ledger.encode(), registers);
    EXPECT_TRUE(completed.empty());
    EXPECT_EQ(shield.far_lod_authority_revision(), 0u);
}
} // namespace

namespace {
TEST(RegionalWaterExecution, NonfiniteAndOutOfRangeSeedHeightsDiscardPreparedArrays) {
    for (const float height : {1.0e10f, std::numeric_limits<float>::infinity()}) {
        TerrainGenParams params;
        params.height_offset = height;
        params.island_mask_enabled = false;
        params.cliffs_enabled = false;
        params.rivers_enabled = false;
        params.lakes_enabled = false;
        SHIELD_WorldSystem shield(nullptr, nullptr, params, 1337);
        WaterSystem water(nullptr, &shield);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(8);
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{std::make_shared<Chunk>(IVec3(0, 0, 0))};
        const auto before = TransactionBytes(*chunks[0]);
        const auto registers = ledger.encode();
        entt::registry registry;
        std::vector<world::RegionWork> completed;
        EXPECT_THROW(water.UpdateRegional(
                         registry, chunks, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                     std::invalid_argument);
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        EXPECT_EQ(ledger.encode(), registers);
        EXPECT_TRUE(completed.empty());
        EXPECT_EQ(shield.far_lod_authority_revision(), 0u);
    }
}

TEST(RegionalWaterTransaction, SourceActivityPublishesInjectionOnlyAndInteriorTargetsOnce) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const bool interior : {false, true}) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0)};
        chunks[0]->ticks_below_threshold = 119;
        chunks[0]->is_water_sleeping.store(true);
        chunks[0]->water_mesh_generated.store(true);
        chunks[0]->water_mesh_dirty_ticks = 14;
        const auto before = TransactionBytes(*chunks[0]);
        Planning::Transaction stage;
        stage.BeginSourceActivity(ledger, 0, chunks, {});
        for (std::size_t cell = 0; cell < 64; ++cell) {
            stage.Inject({chunks[0]->get_id(), cell, 3});
            stage.Inject({chunks[0]->get_id(), cell, 5});
        }
        if (interior) {
            const auto result = stage.StepInterior(chunks[0]->get_id(), shield, {});
            ASSERT_TRUE(result.applied);
            EXPECT_EQ(result.source_mm, 0);
            EXPECT_EQ(result.depth_before, 64 * 1008);
            stage.FinishInterior(chunks[0]->get_id());
            stage.FinishInterior(chunks[0]->get_id());
        }
        EXPECT_EQ(stage.participants_visited(), 1u);
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        std::unordered_set<ChunkID> invalidations;
        stage.Publish(nullptr, &invalidations);
        EXPECT_EQ(Mass(*chunks[0]), 64 * 1008);
        EXPECT_FLOAT_EQ(chunks[0]->max_water_delta_last_tick, 0.008f);
        EXPECT_EQ(chunks[0]->ticks_below_threshold, 0);
        EXPECT_FALSE(chunks[0]->is_water_sleeping.load());
        EXPECT_EQ(chunks[0]->water_mesh_dirty_ticks, 0);
        EXPECT_EQ(invalidations, std::unordered_set<ChunkID>{chunks[0]->get_id()});
        EXPECT_THROW(stage.Publish(), std::invalid_argument);
        EXPECT_EQ(chunks[0]->water_mesh_dirty_ticks, 0);
    }
}

TEST(RegionalWaterTransaction, SourceActivityCapturesAfterPreparationAtEveryResolution) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const int resolution : {2, 4, 8, 16, 32}) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0, 1000, 4)};
        chunks[0]->water_depth_mm.front() = 8000;
        Planning::Transaction stage;
        stage.BeginSourceActivity(ledger, 0, chunks, {});
        if (resolution == 2) {
            const auto before = TransactionBytes(*chunks[0]);
            EXPECT_THROW(stage.PrepareGrid(chunks[0]->get_id(), shield, resolution),
                         std::invalid_argument);
            EXPECT_FALSE(stage.pending());
            EXPECT_EQ(TransactionBytes(*chunks[0]), before);
            continue;
        }
        stage.PrepareGrid(chunks[0]->get_id(), shield, resolution);
        const auto* prepared = stage.staged(chunks[0]->get_id());
        ASSERT_NE(prepared, nullptr);
        const auto origin = prepared->water_depth_mm;
        for (std::size_t cell = 0; cell < origin.size(); ++cell) {
            stage.Inject({chunks[0]->get_id(), cell, 8});
        }
        // Idempotent preparation must not discard the pre-injection origin.
        stage.PrepareGrid(chunks[0]->get_id(), shield, resolution);
        stage.Publish();
        EXPECT_FLOAT_EQ(chunks[0]->max_water_delta_last_tick, 0.008f);
        EXPECT_EQ(chunks[0]->water_mesh_dirty_ticks, 1);
        for (std::size_t cell = 0; cell < origin.size(); ++cell) {
            EXPECT_EQ(chunks[0]->water_depth_mm[cell], origin[cell] + 8);
        }
    }
}

TEST(RegionalWaterTransaction, SourceActivityCoalescesBothAxesAndEveryInteriorSeamOrder) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const bool is_x : {false, true}) {
        for (const int order : {0, 1, 2}) {
            auto ledger = PlanningLedger({{0, 0}});
            const std::vector chunks{TransactionChunk(0, 2000),
                                     TransactionChunkAt(is_x ? IVec3(1, 0, 0) : IVec3(0, 0, 1))};
            for (const auto& chunk : chunks) {
                chunk->water_mesh_generated.store(true);
                chunk->water_mesh_dirty_ticks = 14;
                chunk->ticks_below_threshold = 17;
            }
            Planning::Transaction stage;
            stage.BeginSourceActivity(ledger, 0, chunks, {});
            stage.Inject({chunks[0]->get_id(), 0, 8});
            const auto interior = [&] {
                ASSERT_TRUE(stage.StepInterior(chunks[0]->get_id(), shield, {}).applied);
                stage.FinishInterior(chunks[0]->get_id());
            };
            if (order == 0) {
                interior();
            }
            ASSERT_TRUE(stage.StepFace(chunks[0]->get_id(), chunks[1]->get_id(), is_x).applied);
            if (order == 1) {
                interior();
            }
            std::array<std::int64_t, 2> deltas{};
            for (std::size_t index = 0; index < chunks.size(); ++index) {
                const auto* grid = stage.staged(chunks[index]->get_id());
                ASSERT_NE(grid, nullptr);
                for (std::size_t cell = 0; cell < 64; ++cell) {
                    const auto change = static_cast<std::int64_t>(grid->water_depth_mm[cell]) -
                                        chunks[index]->water_depth_mm[cell];
                    deltas[index] = std::max(deltas[index], change < 0 ? -change : change);
                }
                EXPECT_GT(deltas[index], 1);
            }
            std::unordered_set<ChunkID> invalidations;
            stage.Publish(nullptr, &invalidations);
            for (std::size_t index = 0; index < chunks.size(); ++index) {
                EXPECT_FLOAT_EQ(chunks[index]->max_water_delta_last_tick,
                                static_cast<float>(deltas[index]) / 1000.0f);
                EXPECT_EQ(chunks[index]->water_mesh_dirty_ticks, 0);
                EXPECT_EQ(chunks[index]->ticks_below_threshold, 0);
                EXPECT_FALSE(chunks[index]->is_water_sleeping.load());
                EXPECT_TRUE(invalidations.contains(chunks[index]->get_id()));
            }
        }
    }
}

TEST(RegionalWaterTransaction, SourceActivityCancellationUsesNetDepthAndOneCalmAdvance) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0)};
    chunks[0]->ticks_below_threshold = 118;
    chunks[0]->water_mesh_generated.store(true);
    chunks[0]->water_mesh_dirty_ticks = 14;
    const auto revision_before = chunks[0]->water_revision();
    const auto geometry_before = chunks[0]->water_geometry_revision();
    Planning::Transaction stage;
    stage.BeginSourceActivity(ledger, 0, chunks, {});
    for (std::size_t cell = 0; cell < 64; ++cell) {
        stage.Inject({chunks[0]->get_id(), cell, 8});
    }
    const auto result = stage.StepInterior(chunks[0]->get_id(), shield, {.evap_mm = 8});
    ASSERT_TRUE(result.applied);
    EXPECT_EQ(result.sink_mm, 512);
    stage.FinishInterior(chunks[0]->get_id());
    stage.FinishInterior(chunks[0]->get_id());
    std::unordered_set<ChunkID> invalidations;
    stage.Publish(nullptr, &invalidations);
    EXPECT_EQ(Mass(*chunks[0]), 64000);
    EXPECT_FLOAT_EQ(chunks[0]->max_water_delta_last_tick, 0.0f);
    EXPECT_EQ(chunks[0]->ticks_below_threshold, 119);
    EXPECT_EQ(chunks[0]->water_mesh_dirty_ticks, 14);
    EXPECT_TRUE(chunks[0]->water_mesh_generated.load());
    EXPECT_EQ(chunks[0]->water_mesh_invalidation_version, 0u);
    EXPECT_GT(chunks[0]->water_revision(), revision_before);
    EXPECT_EQ(chunks[0]->water_geometry_revision(), geometry_before);
    EXPECT_TRUE(invalidations.empty());
}

TEST(RegionalWaterTransaction, SourceActivityInjectionRefusalsPreservePublishedState) {
    for (const int failure : {0, 1, 2, 3}) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0)};
        chunks[0]->water_depth_mm.back() = std::numeric_limits<std::int32_t>::max();
        const auto before = TransactionBytes(*chunks[0]);
        const auto registers = ledger.encode();
        Planning::Transaction stage;
        stage.BeginSourceActivity(ledger, 0, chunks, {});
        stage.Inject({chunks[0]->get_id(), 0, 8});
        if (failure == 0) {
            EXPECT_THROW(stage.Inject({chunks[0]->get_id(), 63, 1}), std::invalid_argument);
        } else if (failure == 1) {
            EXPECT_THROW(stage.Inject({chunks[0]->get_id(), 64, 1}), std::invalid_argument);
        } else if (failure == 2) {
            EXPECT_THROW(stage.Inject({chunks[0]->get_id(), 0, -1}), std::invalid_argument);
        } else {
            EXPECT_THROW(stage.Inject({Chunk::calculate_id({1, 0, 0}), 0, 1}),
                         std::invalid_argument);
        }
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        EXPECT_EQ(ledger.encode(), registers);
        EXPECT_THROW(stage.Publish(), std::invalid_argument);
    }
}

TEST(RegionalWaterTransaction, SourceActivityLateRefusalsAndRollbackPreservePublishedState) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 1337);
    for (const int failure : {0, 1, 2, 3}) {
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector chunks{TransactionChunk(0)};
        chunks[0]->water_depth_mm.back() = std::numeric_limits<std::int32_t>::max();
        const auto before = TransactionBytes(*chunks[0]);
        const auto registers = ledger.encode();
        Planning::Transaction stage;
        stage.BeginSourceActivity(ledger, 0, chunks, {});
        stage.Inject({chunks[0]->get_id(), 0, 8});
        if (failure == 0) {
            EXPECT_THROW(stage.PrepareGrid(chunks[0]->get_id(), shield, 16), std::invalid_argument);
        } else if (failure == 1) {
            EXPECT_THROW(stage.StepInterior(chunks[0]->get_id(), shield, {.rain_mm = 1}),
                         std::invalid_argument);
        } else if (failure == 2) {
            stage.Rollback();
        } else {
            // A concurrent authority revision must reject the entire staged publication.
            chunks[0]->mark_water_data_dirty();
            const auto revised = TransactionBytes(*chunks[0]);
            EXPECT_THROW(stage.Publish(), std::invalid_argument);
            EXPECT_EQ(TransactionBytes(*chunks[0]), revised);
            continue;
        }
        EXPECT_FALSE(stage.pending());
        EXPECT_EQ(TransactionBytes(*chunks[0]), before);
        EXPECT_EQ(ledger.encode(), registers);
        EXPECT_THROW(stage.Publish(), std::invalid_argument);
    }
}

TEST(RegionalWaterTransaction, SourceActivityReuseDiscardsRolledBackOrigins) {
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector chunks{TransactionChunk(0)};
    Planning::Transaction reused;
    reused.BeginSourceActivity(ledger, 0, chunks, {});
    reused.Inject({chunks[0]->get_id(), 0, 8});
    reused.Rollback();
    static_cast<void>(ledger.schedule(WorldClock(1)));
    reused.BeginSourceActivity(ledger, 1, chunks, {});
    reused.Inject({chunks[0]->get_id(), 0, 3});
    reused.Publish();
    EXPECT_EQ(chunks[0]->water_depth_mm.front(), 1003);
    EXPECT_FLOAT_EQ(chunks[0]->max_water_delta_last_tick, 0.003f);
}

} // namespace

namespace {
TEST(RegionalWaterAdmission, ColumnsCoalesceAndVisitOnlyBoundedSimulationInputs) {
    auto ledger = PlanningLedger({{0, 0}, {-1, -1}});
    const std::array anchors{Vec3(40, 0, 40), Vec3(-40, 0, -40), Vec3(40, 128, 40)};
    const std::array sources{Vec3(40, -100, 40), Vec3(40, 100, 40)};
    const auto first = Planning::SelectColumns(anchors, sources, ledger);
    EXPECT_EQ(first.size, 2 * Planning::kSimulationRingColumns);
    EXPECT_EQ(first.inputs_visited, 5u);
    auto reversed = anchors;
    std::reverse(reversed.begin(), reversed.end());
    for (int i = 1; i <= 128; ++i) {
        ledger.mark_edited({i, i}, WorldClock{});
    }
    const auto second = Planning::SelectColumns(reversed, sources, ledger);
    EXPECT_EQ(first.ids, second.ids);
    EXPECT_EQ(first.inputs_visited, second.inputs_visited);
    for (std::size_t i = 0; i < first.size; ++i) {
        EXPECT_EQ(Chunk::decode_id(first.ids[i]).y, 0);
        if (i > 0) {
            EXPECT_LT(first.ids[i - 1], first.ids[i]);
        }
    }
}

TEST(RegionalWaterAdmission, EmptyUnknownInvalidFrozenAndWorldBoundaryInputs) {
    auto ledger = PlanningLedger({{-32768, 0}, {32767, 0}});
    EXPECT_EQ(Planning::SelectColumns({}, {}, ledger).size, 0u);
    const std::array unknown{Vec3(40, 0, 40)};
    EXPECT_EQ(Planning::SelectColumns(unknown, {}, ledger).size, 0u);
    const std::array invalid{Vec3(std::numeric_limits<float>::quiet_NaN())};
    EXPECT_EQ(Planning::SelectColumns(invalid, {}, ledger).size, 0u);
    EXPECT_THROW(static_cast<void>(Planning::SelectColumns({}, invalid, ledger)),
                 std::invalid_argument);
    const std::array edges{Vec3(-16777216, 0, 40), Vec3(16777215, 0, 40)};
    const auto columns = Planning::SelectColumns(edges, {}, ledger);
    EXPECT_EQ(columns.size, 30u);
    for (std::size_t i = 0; i < columns.size; ++i) {
        const auto coords = Chunk::decode_id(columns.ids[i]);
        EXPECT_TRUE(coords.x < -1048573 || coords.x > 1048572);
    }
    auto& records = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
    records.at({-32768, 0}).state = RegionState::Frozen;
    records.at({32767, 0}).state = RegionState::Frozen;
    EXPECT_EQ(Planning::SelectColumns(edges, {}, ledger).size, 0u);
}

TEST(RegionalWaterAdmission, ExactCapsAreAcceptedAndOversizedInputsRefuse) {
    auto ledger = PlanningLedger({{0, 0}});
    std::vector<Vec3> anchors(Planning::kMaxSimulationAnchors, Vec3(40, 0, 40));
    std::vector<Vec3> sources(Planning::kMaxSimulationSources, Vec3(40, 0, 40));
    const auto columns = Planning::SelectColumns(anchors, sources, ledger);
    EXPECT_EQ(columns.size, Planning::kSimulationRingColumns);
    EXPECT_EQ(columns.inputs_visited, anchors.size() + sources.size());
    anchors.push_back(Vec3(40, 0, 40));
    EXPECT_THROW(static_cast<void>(Planning::SelectColumns(anchors, sources, ledger)),
                 std::invalid_argument);
    anchors.pop_back();
    sources.push_back(Vec3(40, 0, 40));
    EXPECT_THROW(static_cast<void>(Planning::SelectColumns(anchors, sources, ledger)),
                 std::invalid_argument);
}

TEST(RegionalWaterAdmission, FiveByFiveRingsReachTheExactDeterministicCap) {
    static_assert(Planning::kSimulationRingRadius == 2);
    static_assert(Planning::kSimulationRingColumns == 25);
    static_assert(Planning::kMaxSimulationColumns == 25 * 64 + 256);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}, {0, 1}, {1, 1}});
    std::vector<Vec3> anchors;
    anchors.reserve(Planning::kMaxSimulationAnchors + 1);
    for (int z = 0; z < 8; ++z) {
        for (int x = 0; x < 8; ++x) {
            anchors.emplace_back(static_cast<float>((4 + 6 * x) * CHUNK_SIZE_X),
                                 0.0f,
                                 static_cast<float>((4 + 6 * z) * CHUNK_SIZE_Z));
        }
    }
    const auto rings = Planning::SelectColumns(anchors, {}, ledger);
    EXPECT_EQ(rings.size, 25u * 64u);
    EXPECT_EQ(rings.inputs_visited, 64u);
    std::vector<Vec3> sources;
    sources.reserve(Planning::kMaxSimulationSources + 1);
    for (std::size_t i = 0; i < Planning::kMaxSimulationSources; ++i) {
        sources.emplace_back(static_cast<float>((100 + static_cast<int>(i)) * CHUNK_SIZE_X),
                             0.0f,
                             static_cast<float>(100 * CHUNK_SIZE_Z));
        ledger.mark_edited(ActiveRegionLedger::region_at(sources.back()), WorldClock{});
    }
    const auto full = Planning::SelectColumns(anchors, sources, ledger);
    EXPECT_EQ(full.size, Planning::kMaxSimulationColumns);
    EXPECT_EQ(full.inputs_visited, anchors.size() + sources.size());
    const auto repeated = Planning::SelectColumns(anchors, sources, ledger);
    EXPECT_EQ(full.ids, repeated.ids);
    EXPECT_EQ(full.size, repeated.size);
    EXPECT_EQ(full.inputs_visited, repeated.inputs_visited);
    anchors.push_back(Vec3(0.0f));
    EXPECT_THROW(static_cast<void>(Planning::SelectColumns(anchors, sources, ledger)),
                 std::invalid_argument);
    anchors.pop_back();
    sources.push_back(Vec3(0.0f));
    EXPECT_THROW(static_cast<void>(Planning::SelectColumns(anchors, sources, ledger)),
                 std::invalid_argument);
}

TEST(RegionalWaterAdmission, FiveByFiveRingOrderAndOverlappingColumnsAreDeterministic) {
    auto ledger = PlanningLedger({{0, 0}});
    const std::array anchors{Vec3(4 * CHUNK_SIZE_X, 0, 4 * CHUNK_SIZE_Z)};
    const auto first = Planning::SelectColumns(anchors, {}, ledger);
    ASSERT_EQ(first.size, Planning::kSimulationRingColumns);
    std::array<ChunkID, Planning::kSimulationRingColumns> expected{};
    std::size_t index = 0;
    // Generate each ring row-major, then preserve the canonical sorted output.
    for (int dz = -2; dz <= 2; ++dz) {
        for (int dx = -2; dx <= 2; ++dx) {
            expected[index++] = Chunk::calculate_id({4 + dx, 0, 4 + dz});
        }
    }
    std::sort(expected.begin(), expected.end());
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), first.ids.begin()));
    const auto second = Planning::SelectColumns(anchors, {}, ledger);
    EXPECT_EQ(first.ids, second.ids);
    EXPECT_EQ(first.size, second.size);
    EXPECT_EQ(first.inputs_visited, second.inputs_visited);
    const std::array overlapping{anchors[0], Vec3(6 * CHUNK_SIZE_X, 0, 4 * CHUNK_SIZE_Z)};
    const auto coalesced = Planning::SelectColumns(overlapping, {}, ledger);
    // Two 5x5 rings displaced by two columns share a 3x5 rectangle.
    EXPECT_EQ(coalesced.size, 2 * Planning::kSimulationRingColumns - 3 * 5);
    EXPECT_EQ(coalesced.inputs_visited, overlapping.size());
    for (std::size_t i = 1; i < coalesced.size; ++i) {
        EXPECT_LT(coalesced.ids[i - 1], coalesced.ids[i]);
    }
}

TEST(RegionalWaterAdmission, CrestsUseTheLedgerGateAndCanonicalUniqueOrder) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    const auto active = Chunk::calculate_id({20, 0, 20});
    const auto frozen = Chunk::calculate_id({40, 0, 20});
    const auto absent = Chunk::calculate_id({80, 0, 20});
    auto& records = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
    records.at({1, 0}).state = RegionState::Frozen;
    const std::array anchors{Vec3(64, 0, 64)};
    const std::array sources{Vec3(160, 0, 160)};
    std::array crests{
        active, frozen, absent, Chunk::calculate_id({4, 0, 4}), Chunk::calculate_id({10, 0, 10})};
    std::sort(crests.begin(), crests.end());
    const auto baseline = Planning::SelectColumns(anchors, sources, ledger);
    const auto columns = Planning::SelectColumns(anchors, sources, ledger, crests);
    EXPECT_EQ(columns.size, baseline.size + 1);
    EXPECT_EQ(columns.inputs_visited, baseline.inputs_visited);
    std::vector<ChunkID> expected(
        baseline.ids.begin(), baseline.ids.begin() + static_cast<std::ptrdiff_t>(baseline.size));
    expected.push_back(active);
    std::sort(expected.begin(), expected.end());
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), columns.ids.begin()));
    const auto empty = Planning::SelectColumns(anchors, sources, ledger, {});
    EXPECT_EQ(empty.ids, baseline.ids);
    EXPECT_EQ(empty.size, baseline.size);
    const std::array active_crest{active};
    EXPECT_EQ(Planning::SelectColumns({}, {}, ledger, active_crest).size, 1u);
    records.at({0, 0}).state = RegionState::Frozen;
    EXPECT_EQ(Planning::SelectColumns({}, {}, ledger, active_crest).size, 0u);
    const auto untracked = PlanningLedger({{1, 0}});
    EXPECT_EQ(Planning::SelectColumns({}, {}, untracked, active_crest).size, 0u);
}

TEST(RegionalWaterAdmission, CrestsSpendOnlyRemainingSourceSlotsAfterTheLedgerGate) {
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    auto& records = const_cast<std::map<RegionKey, world::ActiveRegionRecord>&>(ledger.records());
    records.at({1, 0}).state = RegionState::Frozen;
    std::vector<Vec3> sources;
    for (int i = 0; i < 250; ++i) {
        sources.emplace_back(static_cast<float>((i % 25) * CHUNK_SIZE_X),
                             0.0f,
                             static_cast<float>((i / 25) * CHUNK_SIZE_Z));
    }
    std::vector<ChunkID> crests;
    for (int x = 0; x < 20; ++x) {
        crests.push_back(Chunk::calculate_id({x, 0, 20}));
    }
    // Refused owners precede every admitted crest; they must not consume slots.
    crests.push_back(Chunk::calculate_id({40, 0, 0}));
    crests.push_back(Chunk::calculate_id({80, 0, 0}));
    std::sort(crests.begin(), crests.end());
    const auto columns = Planning::SelectColumns({}, sources, ledger, crests);
    EXPECT_EQ(columns.size, 256u);
    EXPECT_LE(columns.size, Planning::kMaxSimulationColumns);
    EXPECT_EQ(columns.inputs_visited, sources.size());
    const auto end = columns.ids.begin() + static_cast<std::ptrdiff_t>(columns.size);
    for (int x = 0; x < 20; ++x) {
        EXPECT_EQ(std::binary_search(columns.ids.begin(), end, Chunk::calculate_id({x, 0, 20})),
                  x < 6);
    }
    for (int i = 250; i < 256; ++i) {
        sources.emplace_back(static_cast<float>(i * CHUNK_SIZE_X), 0.0f, 0.0f);
        ledger.mark_edited(ActiveRegionLedger::region_at(sources.back()), WorldClock{});
    }
    const auto explicit_only = Planning::SelectColumns({}, sources, ledger);
    const auto full = Planning::SelectColumns({}, sources, ledger, crests);
    EXPECT_EQ(full.size, 256u);
    EXPECT_EQ(full.ids, explicit_only.ids);
    sources.emplace_back(0.0f);
    EXPECT_THROW(static_cast<void>(Planning::SelectColumns({}, sources, ledger, crests)),
                 std::invalid_argument);
    crests.clear();
    for (int i = 0; i < 300; ++i) {
        crests.push_back(Chunk::calculate_id({i % 30, 0, i / 30}));
    }
    std::sort(crests.begin(), crests.end());
    const auto crest_only = Planning::SelectColumns({}, {}, ledger, crests);
    EXPECT_EQ(crest_only.size, 256u);
    EXPECT_EQ(crest_only.inputs_visited, 0u);
    EXPECT_TRUE(std::equal(crests.begin(), crests.begin() + 256, crest_only.ids.begin()));
}

TEST(RegionalWaterAdmission, DuplicateCrestAppendsSpendTheRemainingSlotBeforeCoalescing) {
    auto ledger = PlanningLedger({{0, 0}});
    const std::vector<Vec3> sources(255, Vec3(0.0f));
    const std::array crests{Chunk::calculate_id({0, 0, 0}), Chunk::calculate_id({20, 0, 20})};
    const auto columns = Planning::SelectColumns({}, sources, ledger, crests);
    EXPECT_EQ(columns.size, 1u);
    EXPECT_EQ(columns.ids[0], crests[0]);
    EXPECT_EQ(columns.inputs_visited, sources.size());
}

TEST(RegionalWaterAdmission, InvalidCrestWordsAreSkippedWithoutThrowing) {
    auto ledger = PlanningLedger({{0, 0}});
    // All 64 bits encode coordinates, so decoded X/Z always fit the packed range.
    // Nonzero Y and the maximal word are non-column ids and must be ignored.
    const std::array crests{Chunk::calculate_id({4, 1, 4}),
                            Chunk::calculate_id({4, -1, 4}),
                            std::numeric_limits<ChunkID>::max()};
    EXPECT_NO_THROW(static_cast<void>(Planning::SelectColumns({}, {}, ledger, crests)));
    EXPECT_EQ(Planning::SelectColumns({}, {}, ledger, crests).size, 0u);
}

// These execution fixtures explicitly prescribe every participating column.
// Generated crest admission has separate default-terrain integration coverage.
TerrainGenParams AdmissionTerrainParams() {
    TerrainGenParams params;
    params.rivers_enabled = false;
    params.lakes_enabled = false;
    return params;
}

TEST(RegionalWaterAdmission, DisabledAndInvalidPhysicalInputsDoNotAdmitColumns) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    auto ledger = PlanningLedger({{0, 0}});
    entt::registry registry;
    const auto entity = registry.create();
    registry.emplace<Components::TransformComponent>(entity).position = Vec3(40, 0, 40);
    registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = -1.0f;
    std::vector<world::RegionWork> completed;
    const std::array anchors{Vec3(40, 0, 40)};
    water.UpdateRegionalFromSimulation(
        registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
    EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
    EXPECT_THROW(shield.resolve_water_column({0, 0, 0}), std::invalid_argument);
    EXPECT_THROW(shield.inspect_water_column({0, 0, 0}), std::invalid_argument);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    EXPECT_THROW(water.UpdateRegionalFromSimulation(
                     registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                 std::invalid_argument);
    EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
    EXPECT_TRUE(completed.empty());
    water.SetBootPaused(true);
    EXPECT_NO_THROW(water.UpdateRegionalFromSimulation(
        registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed));
}

TEST(RegionalWaterAdmission, SourceOverflowAndRepeatedTicksRefuseBeforeAdmission) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    auto ledger = PlanningLedger({{0, 0}});
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    for (std::size_t i = 0; i <= Planning::kMaxSimulationSources; ++i) {
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position = Vec3(40, 0, 40);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity);
    }
    EXPECT_THROW(water.UpdateRegionalFromSimulation(
                     registry, {}, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                 std::invalid_argument);
    EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
    registry.clear();
    water.UpdateRegionalFromSimulation(registry, {}, ledger, ExecutionSchedule(0, {}), completed);
    const std::array anchors{Vec3(40, 0, 40)};
    EXPECT_THROW(water.UpdateRegionalFromSimulation(
                     registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                 std::invalid_argument);
    EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
}

TEST(RegionalWaterAdmission, EightFractionallyFundedRegionsInitializeOnDeterministicTicks) {
    std::array<std::vector<ChunkID>, 3> expected_visits;
    std::array<std::string, 3> expected_ledgers;
    for (const bool reverse : {false, true}) {
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        auto ledger =
            PlanningLedger({{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {7, 0}});
        std::array<Vec3, 8> anchors{};
        for (std::size_t i = 0; i < anchors.size(); ++i) {
            anchors[i] = Vec3(static_cast<float>(512 * i + 40), 0, 40);
        }
        if (reverse) {
            std::reverse(anchors.begin(), anchors.end());
        }
        std::array<std::uint64_t, 8> first_ticks{};
        first_ticks.fill(WorldClock::kTickLimit);
        entt::registry registry;
        for (std::uint64_t step = 0; step < 3; ++step) {
            const auto tick = step + 1;
            SCOPED_TRACE(::testing::Message() << reverse << ',' << tick);
            const auto schedule = ledger.schedule(WorldClock(tick));
            ASSERT_EQ(schedule.due.size(), anchors.size());
            std::vector<world::RegionWork> completed;
            water.UpdateRegionalFromSimulation(registry, anchors, ledger, schedule, completed);
            const auto& visits = water.regional_work().visits;
            EXPECT_EQ(visits.size(), step == 0 ? 0u : 7u);
            EXPECT_EQ(water.regional_work().residents_visited,
                      Planning::kSimulationRingColumns * anchors.size());
            EXPECT_LE(water.regional_work().participants_visited, 7u);
            for (const auto id : visits) {
                const auto chunk = shield.find_authoritative_chunk(Chunk::decode_id(id));
                ASSERT_NE(chunk, nullptr);
                EXPECT_TRUE(chunk->has_complete_water_state());
                const auto owner = static_cast<std::size_t>(chunk->get_coords().x / 32);
                ASSERT_LT(owner, first_ticks.size());
                first_ticks[owner] = std::min(first_ticks[owner], tick);
            }
            if (reverse) {
                EXPECT_EQ(visits, expected_visits[step]);
                EXPECT_EQ(ledger.encode(), expected_ledgers[step]);
            } else {
                expected_visits[step] = visits;
                expected_ledgers[step] = ledger.encode();
            }
        }
        // Seven windows split eight ways: nobody at tick 1, seven owners
        // at tick 2, then the last owner wins the debt ranking at tick 3.
        EXPECT_EQ(first_ticks, (std::array<std::uint64_t, 8>{2, 2, 2, 2, 2, 2, 2, 3}));
    }
}

TEST(RegionalWaterAdmission, ThreeWindowBorderFundingKeepsBothEndpointsFlowingAcrossTicks) {
    for (const bool is_x : {false, true}) {
        SCOPED_TRACE(is_x);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(8);
        water.SetHydrology(true, 0, 0);
        const auto first = TransactionChunkAt(is_x ? IVec3(31, 0, 0) : IVec3(0, 0, 31), 2000);
        const auto second = TransactionChunkAt(is_x ? IVec3(32, 0, 0) : IVec3(0, 0, 32), 1000);
        auto ledger = PlanningLedger({{0, 0}, is_x ? RegionKey{1, 0} : RegionKey{0, 1}});
        entt::registry registry;
        for (const auto& chunk : {first, second}) {
            chunk->set_state(ChunkState::Idle);
            chunk->set_water_authority();
            ASSERT_TRUE(shield.adopt_streamed_chunk(chunk));
            const auto entity = registry.create();
            const auto coords = chunk->get_coords();
            registry.emplace<Components::TransformComponent>(entity).position =
                Vec3(static_cast<float>(coords.x * CHUNK_SIZE_X + 8),
                     0,
                     static_cast<float>(coords.z * CHUNK_SIZE_Z + 8));
            registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
        }
        for (std::uint64_t tick = 1; tick <= 8; ++tick) {
            SCOPED_TRACE(tick);
            const auto before = Mass(*second);
            const auto total = Mass(*first) + before;
            std::vector<world::RegionWork> completed;
            water.UpdateRegionalFromSimulation(registry,
                                               {},
                                               ledger,
                                               ledger.schedule(WorldClock(tick)),
                                               completed,
                                               3 * kPlanningCapacity);
            EXPECT_EQ(water.regional_work().border_windows, 2u);
            EXPECT_EQ(water.regional_work().participants_visited, 2u);
            EXPECT_GT(Mass(*second), before);
            EXPECT_EQ(Mass(*first) + Mass(*second), total);
            EXPECT_EQ(shield.water_columns_generated(), 0u);
        }
    }
}

TEST(RegionalWaterAdmission, SleepingInteriorRefundsExcludeBorderOnlyDemandAndCannotStarveSources) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(8);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    entt::registry registry;
    std::vector<IVec3> committed;
    std::map<ChunkID, std::shared_ptr<Chunk>> chunks;
    for (const int x : {31, 32, 34, 36}) {
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position =
            Vec3(static_cast<float>(x * CHUNK_SIZE_X + 8), 0, 8);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate =
            x <= 32 ? 1.0f : 0.0f;
        const IVec3 coords{x, 0, 0};
        auto chunk = TransactionChunkAt(coords, 0);
        chunk->heightmap_data.assign(289, 1.0f);
        chunk->set_state(ChunkState::Idle);
        chunk->set_water_authority();
        chunk->is_water_sleeping.store(x > 32);
        chunks.emplace(chunk->get_id(), chunk);
        committed.push_back(coords);
    }
    shield.remember_durable_chunks(committed);
    shield.set_durable_chunk_loader(
        [&](const IVec3& coords) { return chunks.at(Chunk::calculate_id(coords)); }, {});
    const auto first = Chunk::calculate_id({31, 0, 0});
    const auto second = Chunk::calculate_id({32, 0, 0});
    std::size_t first_steps = 0, refunds = 0;
    for (std::uint64_t tick = 1; tick <= 32; ++tick) {
        SCOPED_TRACE(tick);
        const auto cursor = ledger.records().at({1, 0}).water_cursor;
        const auto previous = ledger.water_debts().find({1, 0});
        // One interior window credits the four funding candidates in a 1:3 ratio.
        const auto credited = (previous == ledger.water_debts().end() ? 0 : previous->second) +
                              3 * world::water_share::kQ32 / 4;
        std::vector<world::RegionWork> completed;
        ASSERT_NO_THROW(water.UpdateRegionalFromSimulation(
            registry, {}, ledger, ledger.schedule(WorldClock(tick)), completed, 480));
        const auto& work = water.regional_work();
        EXPECT_EQ(work.border_windows, 2u);
        EXPECT_LE(work.visits.size(), 1u);
        const auto debt = ledger.water_debts().find({1, 0});
        const auto carried = debt == ledger.water_debts().end() ? 0 : debt->second;
        // With one window and a three-column ring, every grant changes the cursor.
        const bool second_funded = ledger.records().at({1, 0}).water_cursor != cursor;
        const bool second_executed =
            std::binary_search(work.visits.begin(), work.visits.end(), second);
        if (second_executed) {
            EXPECT_TRUE(second_funded);
            EXPECT_EQ(carried + world::water_share::kQ32, credited);
        } else if (second_funded) {
            ++refunds;
            // The only eligible endpoint is border-only on a sleeping grant.
            // No funded interior executes, so the refund cap is zero.
            EXPECT_EQ(carried, 0u);
        } else {
            // water_share::allocate ranks post-credit debt once, with key-order ties.
            // Reconcile preserves ungranted credit even when it exceeds one window.
            EXPECT_EQ(carried, credited);
        }
        if (std::binary_search(work.visits.begin(), work.visits.end(), first)) {
            ++first_steps;
            EXPECT_GT(work.source_mm, 0);
            EXPECT_GT(Mass(*chunks.at(first)), 0);
        }
        if (tick == 8) {
            EXPECT_GT(first_steps, 0u);
        }
    }
    EXPECT_GT(first_steps, 0u);
    EXPECT_GT(refunds, 0u);
}

TEST(RegionalWaterAdmission, LargeLedgerSchedulesFundOnlySelectedDueOwnersInCanonicalOrder) {
    std::array<std::vector<ChunkID>, 4> expected_visits;
    std::array<std::string, 4> expected_ledgers;
    for (const bool reverse : {false, true}) {
        // Empty, one owner, two owners, and a selected owner absent from due.
        for (const std::size_t selection : {0u, 1u, 2u, 3u}) {
            SCOPED_TRACE(::testing::Message() << reverse << ',' << selection);
            SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
            WaterSystem water(nullptr, &shield);
            shield.SetWaterSystem(&water);
            shield.set_durable_residency(true);
            water.SetRegionalScheduling(true);
            water.SetSimResolution(8);
            auto ledger = PlanningLedger({});
            for (int x = 0; x < 2048; ++x) {
                ledger.mark_edited({x, 0}, WorldClock{});
            }
            ledger.set_water_cursor({3, 0}, 17);
            ASSERT_TRUE(ledger.set_water_debts({{{3, 0}, world::water_share::kQ32}}));
            auto schedule = ledger.schedule(WorldClock(1));
            if (selection == 3) {
                std::erase(schedule.due, RegionKey{2, 0});
            }
            ASSERT_GT(schedule.due.size(), Planning::kMaxSimulationColumns);
            if (reverse) {
                std::reverse(schedule.due.begin(), schedule.due.end());
            }
            const std::array anchors{Vec3(40, 0, 40), Vec3(1064, 0, 40)};
            const auto anchor_count = std::min(selection, std::size_t{2});
            const auto due_count = selection == 3 ? std::size_t{1} : selection;
            entt::registry registry;
            std::vector<world::RegionWork> completed;
            ASSERT_NO_THROW(water.UpdateRegionalFromSimulation(registry,
                                                               {anchors.data(), anchor_count},
                                                               ledger,
                                                               schedule,
                                                               completed,
                                                               due_count * kPlanningCapacity));
            const auto& work = water.regional_work();
            EXPECT_EQ(work.visits.size(), due_count);
            EXPECT_EQ(work.allocated_windows, due_count);
            EXPECT_EQ(work.participants_visited, due_count);
            EXPECT_EQ(work.residents_visited, Planning::kSimulationRingColumns * anchor_count);
            EXPECT_EQ(shield.water_columns_generated(), due_count);
            EXPECT_EQ(completed.size(), due_count);
            for (const auto& contribution : completed) {
                EXPECT_TRUE(contribution.key == (RegionKey{0, 0}) ||
                            (due_count == 2 && contribution.key == (RegionKey{2, 0})));
            }
            for (int x = 0; x < 2048; ++x) {
                const bool funded_owner = (due_count > 0 && x == 0) || (due_count == 2 && x == 2);
                EXPECT_EQ(ledger.records().at({x, 0}).water_cursor,
                          x == 3 ? 17u : (funded_owner ? 1u : 0u));
            }
            EXPECT_EQ(ledger.water_debts(),
                      (ActiveRegionLedger::WaterDebts{{{3, 0}, world::water_share::kQ32}}));
            if (reverse) {
                EXPECT_EQ(work.visits, expected_visits[selection]);
                EXPECT_EQ(ledger.encode(), expected_ledgers[selection]);
            } else {
                expected_visits[selection] = work.visits;
                expected_ledgers[selection] = ledger.encode();
            }
        }
    }
}

TEST(RegionalWaterAdmission, BorderFundingPayloadRefusalPreservesBothOwnersAccounting) {
    for (int payload = 0; payload < 3; ++payload) {
        SCOPED_TRACE(payload);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(8);
        auto ledger = PlanningLedger({{0, 0}, {1, 0}});
        entt::registry registry;
        for (const int x : {31, 32}) {
            const auto entity = registry.create();
            registry.emplace<Components::TransformComponent>(entity).position =
                Vec3(static_cast<float>(x * CHUNK_SIZE_X + 8), 0, 8);
            registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
        }
        shield.remember_durable_chunks({{32, 0, 0}});
        std::size_t reads = 0;
        shield.set_durable_chunk_loader(
            [&](const IVec3& coords) -> std::shared_ptr<Chunk> {
                ++reads;
                if (coords.x == 32) {
                    if (payload == 0) {
                        throw std::runtime_error("unavailable committed water");
                    }
                    if (payload == 1) {
                        return nullptr;
                    }
                }
                auto chunk = TransactionChunkAt(coords);
                chunk->heightmap_data.assign(289, 1.0f);
                chunk->set_state(ChunkState::Idle);
                chunk->set_water_authority();
                if (coords.x == 32) {
                    chunk->water_edge_flux.pop_back();
                }
                return chunk;
            },
            {});
        const auto registers = ledger.encode();
        std::vector<world::RegionWork> completed;
        EXPECT_THROW(water.UpdateRegionalFromSimulation(registry,
                                                        {},
                                                        ledger,
                                                        ExecutionSchedule(0, {{0, 0}, {1, 0}}),
                                                        completed,
                                                        3 * kPlanningCapacity),
                     std::invalid_argument);
        EXPECT_EQ(reads, 1u);
        EXPECT_EQ(shield.water_columns_generated(), 1u);
        EXPECT_EQ(ledger.encode(), registers);
        EXPECT_TRUE(completed.empty());
        EXPECT_TRUE(water.regional_work().visits.empty());
        EXPECT_TRUE(shield.snapshot_parked_chunks().empty());
    }
}

TEST(RegionalWaterAdmission, FundingCapsOwnerGrantsBeforeServingRemainingOwners) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(8);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    constexpr auto unit = world::water_share::kQ32;
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 4 * unit}}));
    entt::registry registry;
    for (const int x : {0, 32, 34, 36}) {
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position =
            Vec3(static_cast<float>(x * CHUNK_SIZE_X + 8), 0, 8);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
    }
    std::vector<world::RegionWork> completed;
    water.UpdateRegionalFromSimulation(registry,
                                       {},
                                       ledger,
                                       ExecutionSchedule(0, {{0, 0}, {1, 0}}),
                                       completed,
                                       4 * kPlanningCapacity);
    EXPECT_EQ(water.regional_work().visits.size(), 4u);
    EXPECT_EQ(shield.water_columns_generated(), 4u);
    EXPECT_EQ(ledger.water_debts(), (ActiveRegionLedger::WaterDebts{{{0, 0}, 4 * unit}}));
}

TEST(RegionalWaterAdmission, ZeroWindowOwnersRetainFundingAccountingAndReceiveLaterService) {
    for (const std::uint64_t windows : {1u, 2u}) {
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(8);
        auto ledger = PlanningLedger({{0, 0}, {1, 0}, {2, 0}, {3, 0}});
        entt::registry registry;
        std::vector<Planning::Resident> residents;
        for (int owner = 0; owner < 4; ++owner) {
            const auto entity = registry.create();
            registry.emplace<Components::TransformComponent>(entity).position =
                Vec3(static_cast<float>(owner * 32 * CHUNK_SIZE_X + 8), 0, 8);
            registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
            residents.push_back(
                {.id = Chunk::calculate_id({owner * 32, 0, 0}), .initialized = false});
            ledger.set_water_cursor({owner, 0}, 17);
        }
        std::array<bool, 4> served{}, deferred{};
        for (std::uint64_t tick = 1; tick <= 16; ++tick) {
            SCOPED_TRACE(::testing::Message() << windows << ',' << tick);
            const auto schedule = ledger.schedule(WorldClock(tick));
            const auto funding = Planning::Build(
                residents, {}, ledger, schedule, {8, windows * kPlanningCapacity, false});
            ASSERT_EQ(funding.regions.size(), 4u);
            std::vector<world::RegionWork> completed;
            ASSERT_NO_THROW(water.UpdateRegionalFromSimulation(
                registry, {}, ledger, schedule, completed, windows * kPlanningCapacity));
            EXPECT_EQ(water.regional_work().visits, funding.interiors);
            for (const auto& region : funding.regions) {
                const auto index = static_cast<std::size_t>(region.owner.x);
                const auto& record = ledger.records().at(region.owner);
                const auto debt = ledger.water_debts().find(region.owner);
                EXPECT_EQ(record.water_cursor, region.next_cursor);
                EXPECT_EQ(record.cadence_shift, region.cadence_shift);
                EXPECT_EQ(record.cadence_phase, region.cadence_phase);
                EXPECT_EQ(debt == ledger.water_debts().end() ? 0 : debt->second, region.debt);
                if (region.windows == 0) {
                    deferred[index] = true;
                } else {
                    served[index] = true;
                }
            }
        }
        EXPECT_TRUE(std::all_of(served.begin(), served.end(), [](bool value) { return value; }));
        EXPECT_TRUE(
            std::all_of(deferred.begin(), deferred.end(), [](bool value) { return value; }));
    }
}

TEST(RegionalWaterAdmission, BorderParticipantsCannotDisplaceFundedInteriorIdentities) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(8);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    entt::registry registry;
    std::vector<IVec3> committed;
    std::map<ChunkID, std::shared_ptr<Chunk>> chunks;
    for (const int x : {31, 32, 34}) {
        const auto entity = registry.create();
        const Vec3 position(static_cast<float>(x * CHUNK_SIZE_X + 8), 0, 8);
        registry.emplace<Components::TransformComponent>(entity).position = position;
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 1.0f;
        const IVec3 coords{x, 0, 0};
        auto chunk = TransactionChunkAt(coords, 0);
        chunk->heightmap_data.assign(289, 1.0f);
        chunk->set_state(ChunkState::Idle);
        chunk->set_water_authority();
        chunks.emplace(chunk->get_id(), chunk);
        committed.push_back(coords);
    }
    shield.remember_durable_chunks(committed);
    shield.set_durable_chunk_loader(
        [&](const IVec3& coords) { return chunks.at(Chunk::calculate_id(coords)); }, {});
    const auto target = Chunk::calculate_id({34, 0, 0});
    const std::array<ChunkID, 3> columns{
        Chunk::calculate_id({31, 0, 0}), Chunk::calculate_id({32, 0, 0}), target};
    // Production funding (worst-case preparation columns) is internal. Assert on
    // execution: the 31|32 border pair pulls 32 into every narrowed snapshot, so
    // an ascending re-selection would let 32 displace a funded 34 forever.
    std::size_t target_steps = 0;
    for (std::uint64_t tick = 1; tick <= 16; ++tick) {
        SCOPED_TRACE(tick);
        const auto schedule = ledger.schedule(WorldClock(tick));
        const auto before = Mass(*chunks.at(target));
        std::vector<world::RegionWork> completed;
        ASSERT_NO_THROW(water.UpdateRegionalFromSimulation(
            registry, {}, ledger, schedule, completed, 3 * kPlanningCapacity));
        const auto& visits = water.regional_work().visits;
        EXPECT_TRUE(std::is_sorted(visits.begin(), visits.end()));
        for (const auto visit : visits) {
            EXPECT_NE(std::find(columns.begin(), columns.end(), visit), columns.end());
        }
        if (std::binary_search(visits.begin(), visits.end(), target)) {
            ++target_steps;
            EXPECT_GT(Mass(*chunks.at(target)), before);
            EXPECT_GT(water.regional_work().source_mm, 0);
        } else {
            EXPECT_EQ(Mass(*chunks.at(target)), before);
        }
    }
    EXPECT_GT(target_steps, 0u);
}

TEST(RegionalWaterAdmission, IdleFundedInteriorCannotBeReplacedByAnAwakeBorderParticipant) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(8);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    ledger.set_water_cursor({1, 0}, 1);
    ASSERT_TRUE(ledger.set_water_debts({{{1, 0}, world::water_share::kQ32}}));
    entt::registry registry;
    std::vector<IVec3> committed;
    std::map<ChunkID, std::shared_ptr<Chunk>> chunks;
    for (const int x : {31, 32, 34}) {
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position =
            Vec3(static_cast<float>(x * CHUNK_SIZE_X + 8), 0, 8);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
        const IVec3 coords{x, 0, 0};
        auto chunk = TransactionChunkAt(coords);
        chunk->heightmap_data.assign(289, 1.0f);
        chunk->set_state(ChunkState::Idle);
        chunk->set_water_authority();
        chunk->is_water_sleeping.store(x == 34);
        chunks.emplace(chunk->get_id(), chunk);
        committed.push_back(coords);
    }
    shield.remember_durable_chunks(committed);
    shield.set_durable_chunk_loader(
        [&](const IVec3& coords) { return chunks.at(Chunk::calculate_id(coords)); }, {});
    const auto before = TransactionBytes(*chunks.at(Chunk::calculate_id({34, 0, 0})));
    std::vector<world::RegionWork> completed;
    ASSERT_NO_THROW(water.UpdateRegionalFromSimulation(registry,
                                                       {},
                                                       ledger,
                                                       ExecutionSchedule(0, {{0, 0}, {1, 0}}),
                                                       completed,
                                                       3 * kPlanningCapacity));
    EXPECT_TRUE(water.regional_work().visits.empty());
    EXPECT_EQ(water.regional_work().allocated_windows, 0u);
    EXPECT_EQ(water.regional_work().border_windows, 2u);
    EXPECT_EQ(ledger.records().at({1, 0}).water_cursor, 0u);
    EXPECT_FALSE(ledger.water_debts().contains({1, 0}));
    EXPECT_EQ(TransactionBytes(*chunks.at(Chunk::calculate_id({34, 0, 0}))), before);
}

TEST(RegionalWaterAdmission, ReconciliationPreservesTheFullColumnCursorRing) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}});
    entt::registry registry;
    std::array<ChunkID, 9> ids{};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        // Isolated columns prevent pair opportunities from changing cursor service.
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position =
            Vec3(static_cast<float>(32 * i + 8), 0, 8);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
        ids[i] = Chunk::calculate_id({static_cast<int>(2 * i), 0, 0});
    }
    std::sort(ids.begin(), ids.end());
    for (std::size_t tick = 0; tick < 2; ++tick) {
        SCOPED_TRACE(tick);
        const auto schedule = ledger.schedule(WorldClock(tick + 1));
        std::vector<world::RegionWork> completed;
        water.UpdateRegionalFromSimulation(registry, {}, ledger, schedule, completed);
        std::vector<ChunkID> expected;
        for (std::size_t offset = 0; offset < 7; ++offset) {
            expected.push_back(ids[(7 * tick + offset) % ids.size()]);
        }
        std::sort(expected.begin(), expected.end());
        EXPECT_EQ(water.regional_work().visits, expected);
        EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, (7 * (tick + 1)) % ids.size());
    }
    for (const auto id : ids) {
        const auto chunk = shield.find_authoritative_chunk(Chunk::decode_id(id));
        ASSERT_NE(chunk, nullptr);
        EXPECT_TRUE(chunk->has_complete_water_state());
    }
    EXPECT_EQ(shield.water_columns_generated(), ids.size());
}

TEST(RegionalWaterAdmission, ZeroWholeWindowTickCarriesCreditIntoTheNextGrant) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    const std::array anchors{Vec3(40, 0, 40), Vec3(552, 0, 40)};
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    constexpr std::uint64_t window_capacity = 2 * 16 * 16 + 4 * 16;
    const auto first_schedule = ledger.schedule(WorldClock(1));
    water.UpdateRegionalFromSimulation(
        registry, anchors, ledger, first_schedule, completed, window_capacity);
    EXPECT_TRUE(water.regional_work().visits.empty());
    EXPECT_TRUE(completed.empty());
    EXPECT_EQ(shield.water_columns_generated(), 0u);
    const ActiveRegionLedger::WaterDebts half_credit{{{0, 0}, world::water_share::kQ32 / 2},
                                                     {{1, 0}, world::water_share::kQ32 / 2}};
    EXPECT_EQ(ledger.water_debts(), half_credit);
    // The existing ledger encoding must retain the fractional accounting too.
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), restored, error)) << error;
    ledger = std::move(restored);
    const auto next_schedule = ledger.schedule(WorldClock(2));
    water.UpdateRegionalFromSimulation(
        registry, anchors, ledger, next_schedule, completed, window_capacity);
    const auto columns = Planning::SelectColumns(anchors, {}, ledger);
    ASSERT_GT(columns.size, 0u);
    EXPECT_EQ(water.regional_work().visits, std::vector<ChunkID>{columns.ids[0]});
    const ActiveRegionLedger::WaterDebts remaining_credit{{{1, 0}, world::water_share::kQ32}};
    EXPECT_EQ(ledger.water_debts(), remaining_credit);
    EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, 1u);
    EXPECT_EQ(ledger.records().at({1, 0}).water_cursor, 0u);
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].key, (RegionKey{0, 0}));
    EXPECT_EQ(completed[0].water_cells, 256u);
}

TEST(RegionalWaterAdmission, SleepingFundedColumnsBoundCreditWithoutResettingTheCursor) {
    for (const std::uint64_t saved :
         {std::uint64_t{0}, world::water_share::kMaxDebt - 7 * world::water_share::kQ32}) {
        for (const bool one_awake : {false, true}) {
            SCOPED_TRACE(::testing::Message() << saved << ',' << one_awake);
            SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
            WaterSystem water(nullptr, &shield);
            shield.SetWaterSystem(&water);
            shield.set_durable_residency(true);
            water.SetRegionalScheduling(true);
            water.SetSimResolution(16);
            auto ledger = PlanningLedger({{0, 0}});
            ASSERT_TRUE(ledger.set_water_debts(
                saved == 0 ? ActiveRegionLedger::WaterDebts{}
                           : ActiveRegionLedger::WaterDebts{{{0, 0}, saved}}));
            entt::registry registry;
            std::vector<IVec3> committed;
            for (int x = 0; x < 18; x += 2) {
                const auto entity = registry.create();
                registry.emplace<Components::TransformComponent>(entity).position =
                    Vec3(static_cast<float>(16 * x + 8), 0, 8);
                registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
                committed.emplace_back(x, 0, 0);
            }
            shield.remember_durable_chunks(committed);
            std::size_t reads = 0;
            shield.set_durable_chunk_loader(
                [&](const IVec3& coords) {
                    ++reads;
                    auto chunk = TransactionChunkAt(coords, 1000, 16);
                    chunk->heightmap_data.assign(289, 1.0f);
                    chunk->set_state(ChunkState::Idle);
                    chunk->set_water_authority();
                    chunk->is_water_sleeping.store(!one_awake || coords.x != 0);
                    return chunk;
                },
                {});
            std::vector<world::RegionWork> completed;
            water.UpdateRegionalFromSimulation(
                registry, {}, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
            EXPECT_EQ(reads, 7u);
            const auto executed = one_awake ? std::uint64_t{1} : std::uint64_t{0};
            EXPECT_EQ(water.regional_work().participants_visited, executed);
            EXPECT_EQ(water.regional_work().visits.size(), executed);
            EXPECT_EQ(completed.size(), executed);
            EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, 7u);
            const auto carried = std::min(saved + (7 - executed) * world::water_share::kQ32,
                                          executed * world::water_share::kQ32);
            ActiveRegionLedger::WaterDebts returned_credit;
            if (carried != 0) {
                returned_credit.emplace(RegionKey{0, 0}, carried);
            }
            EXPECT_EQ(ledger.water_debts(), returned_credit);
        }
    }
}

void CheckSleepingOwnerProgress(bool wake) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    const std::array anchors{Vec3(40, 0, 40), Vec3(552, 0, 40)};
    const auto columns = Planning::SelectColumns(anchors, {}, ledger);
    ASSERT_EQ(columns.size, 2 * Planning::kSimulationRingColumns); // Equal owners; seven windows.
    std::vector<IVec3> committed;
    std::map<ChunkID, std::shared_ptr<Chunk>> chunks;
    for (std::size_t i = 0; i < columns.size; ++i) {
        const auto coords = Chunk::decode_id(columns.ids[i]);
        auto chunk = TransactionChunkAt(coords, 1000, 16);
        chunk->heightmap_data.assign(289, 1.0f);
        chunk->set_state(ChunkState::Idle);
        chunk->set_water_authority();
        chunks.emplace(columns.ids[i], chunk);
        committed.push_back(coords);
    }
    shield.remember_durable_chunks(committed);
    shield.set_durable_chunk_loader(
        [&](const IVec3& coords) { return chunks.at(Chunk::calculate_id(coords)); }, {});
    entt::registry registry;
    constexpr std::uint64_t sleeping_ticks = 24;
    std::array<std::uint64_t, 2> awake_totals{};
    const auto ticks = wake ? 2 * sleeping_ticks : sleeping_ticks;
    for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
        SCOPED_TRACE(::testing::Message() << wake << ',' << tick);
        const bool sleeping = tick <= sleeping_ticks;
        for (const auto& [id, chunk] : chunks) {
            chunk->is_water_sleeping.store(sleeping && Chunk::decode_id(id).x < 32);
        }
        const auto schedule = ledger.schedule(WorldClock(tick));
        ASSERT_EQ(schedule.due.size(), 2u);
        std::vector<world::RegionWork> completed;
        water.UpdateRegionalFromSimulation(registry, anchors, ledger, schedule, completed);
        const auto& work = water.regional_work();
        EXPECT_EQ(work.global_windows, 7u);
        EXPECT_EQ(work.residents_visited, 2 * Planning::kSimulationRingColumns);
        EXPECT_LE(work.participants_visited, 7u);
        std::array<std::uint64_t, 2> steps{};
        for (const auto id : work.visits) {
            const auto owner = static_cast<std::size_t>(Chunk::decode_id(id).x / 32);
            ASSERT_LT(owner, steps.size());
            ++steps[owner];
        }
        // The awake owner receives at least its three whole windows every tick,
        // even while the first owner's funded payloads all turn out to be idle.
        EXPECT_GE(steps[1], 3u);
        const auto idle_debt = ledger.water_debts().find({0, 0});
        const auto carried = idle_debt == ledger.water_debts().end() ? 0 : idle_debt->second;
        EXPECT_LE(carried, world::water_share::kMaxDebt);
        if (sleeping) {
            EXPECT_EQ(steps[0], 0u);
            EXPECT_EQ(carried, 0u);
        } else {
            EXPECT_GE(steps[0], 3u);
            awake_totals[0] += steps[0];
            awake_totals[1] += steps[1];
        }
    }
    if (wake) {
        EXPECT_GE(awake_totals[0], 3 * sleeping_ticks);
        EXPECT_GE(awake_totals[1], 3 * sleeping_ticks);
        EXPECT_LE(awake_totals[0], awake_totals[1] + 1);
        EXPECT_LE(awake_totals[1], awake_totals[0] + 1);
    }
}

TEST(RegionalWaterAdmission, SleepingOwnerCannotStarveAnAwakeOwnerAcrossTicks) {
    CheckSleepingOwnerProgress(false);
}

TEST(RegionalWaterAdmission, WakingOwnerResumesFairProgressWithoutIdleCredit) {
    CheckSleepingOwnerProgress(true);
}

TEST(RegionalWaterAdmission, ReconciliationDoesNotRecreditFundedOwnersNearTheDebtCap) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    // Each owner can accept its original 3.5-window share. Recrediting the
    // funded subset as a sole owner would overflow its checked debt cap.
    const auto saved = world::water_share::kMaxDebt - 7 * world::water_share::kQ32 / 2;
    ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, saved}, {{1, 0}, saved}}));
    const std::array anchors{Vec3(40, 0, 40), Vec3(552, 0, 40)};
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    ASSERT_NO_THROW(water.UpdateRegionalFromSimulation(
        registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}, {1, 0}}), completed));
    EXPECT_EQ(water.regional_work().visits.size(), 7u);
    const ActiveRegionLedger::WaterDebts expected{
        {{0, 0}, world::water_share::kMaxDebt - 7 * world::water_share::kQ32},
        {{1, 0}, world::water_share::kMaxDebt}};
    EXPECT_EQ(ledger.water_debts(), expected);
    EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, 7u);
    EXPECT_EQ(ledger.records().at({1, 0}).water_cursor, 0u);
}

TEST(RegionalWaterAdmission, OddPairReconciliationPublishesTheFundingCursor) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}});
    ledger.set_water_cursor({0, 0}, 8);
    const auto schedule = ledger.schedule(WorldClock(1));
    const std::array anchors{Vec3(40, 0, 40)};
    const auto columns = Planning::SelectColumns(anchors, {}, ledger);
    std::vector<Planning::Resident> residents;
    for (std::size_t i = 0; i < columns.size; ++i) {
        residents.push_back({.id = columns.ids[i], .initialized = false});
    }
    const auto funding = Planning::Build(residents, {}, ledger, schedule, {16, 4096, false});
    ASSERT_EQ(funding.regions.size(), 1u);
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    water.UpdateRegionalFromSimulation(registry, anchors, ledger, schedule, completed);
    EXPECT_EQ(water.regional_work().visits, funding.interiors);
    EXPECT_EQ(ledger.records().at({0, 0}).water_cursor, funding.regions[0].next_cursor);
    EXPECT_TRUE(ledger.water_debts().empty());
}

TEST(RegionalWaterAdmission, FailedFundedPayloadResolutionDiscardsFundingAccounting) {
    for (const bool unreadable : {false, true}) {
        SCOPED_TRACE(unreadable);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        auto ledger = PlanningLedger({{0, 0}});
        ledger.set_water_cursor({0, 0}, 4);
        ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 17}}));
        const auto before = ledger.encode();
        const std::array anchors{Vec3(40, 0, 40)};
        const auto columns = Planning::SelectColumns(anchors, {}, ledger);
        std::vector<IVec3> committed;
        for (std::size_t i = 0; i < columns.size; ++i) {
            committed.push_back(Chunk::decode_id(columns.ids[i]));
        }
        shield.remember_durable_chunks(committed);
        std::size_t reads = 0;
        shield.set_durable_chunk_loader(
            [&](const IVec3& coords) {
                ++reads;
                if (unreadable) {
                    throw std::runtime_error("unavailable committed water");
                }
                auto chunk = TransactionChunkAt(coords, 1000, 16);
                chunk->heightmap_data.assign(289, 1.0f);
                chunk->set_state(ChunkState::Idle);
                chunk->set_water_authority();
                chunk->water_edge_flux.pop_back();
                return chunk;
            },
            {});
        entt::registry registry;
        std::vector<world::RegionWork> completed{{.key = {0, 0}, .water_cells = 23}};
        const auto before_completed = CompletionBytes(completed);
        EXPECT_THROW(water.UpdateRegionalFromSimulation(
                         registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                     std::invalid_argument);
        EXPECT_EQ(reads, 1u);
        EXPECT_EQ(ledger.encode(), before);
        EXPECT_EQ(CompletionBytes(completed), before_completed);
        EXPECT_EQ(shield.water_columns_generated(), 0u);
        EXPECT_TRUE(water.regional_work().visits.empty());
    }
}

TEST(RegionalWaterAdmission, TerrainGenerationIsFundedBeforeResolvingSixtyFourAnchors) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}});
    std::array<Vec3, Planning::kMaxSimulationAnchors> anchors{};
    // Each 5x5 ring stays inside its own region (80 m spacing, 36 anchors per region),
    // so no cross-region seam competes with the funded terrain windows.
    for (std::size_t i = 0; i < anchors.size(); ++i) {
        const auto region = static_cast<float>(512 * (i / 36));
        anchors[i] = Vec3(region + static_cast<float>(40 + 80 * ((i % 36) % 6)),
                          0,
                          static_cast<float>(40 + 80 * ((i % 36) / 6)));
    }
    const auto schedule = ExecutionSchedule(0, {{0, 0}, {1, 0}});
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    water.UpdateRegionalFromSimulation(registry, anchors, ledger, schedule, completed);
    constexpr std::uint64_t funded_bound = 4096 / (2 * 16 * 16 + 4 * 16);
    EXPECT_EQ(water.regional_work().residents_visited,
              Planning::kSimulationRingColumns * anchors.size());
    EXPECT_GT(shield.water_columns_generated(), 0u);
    EXPECT_LE(shield.water_columns_generated(), funded_bound);
    EXPECT_EQ(shield.water_columns_generated(), water.regional_work().participants_visited);
    EXPECT_LE(water.regional_work().total_cells, 4096u);
}

TEST(RegionalWaterAdmission, SavedTerrainReadsAreFundedBeforeResolvingSixtyFourAnchors) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}, {1, 0}, {0, 1}, {1, 1}});
    std::array<Vec3, Planning::kMaxSimulationAnchors> anchors{};
    for (std::size_t i = 0; i < anchors.size(); ++i) {
        anchors[i] =
            Vec3(static_cast<float>(40 + 96 * (i % 8)), 0, static_cast<float>(40 + 96 * (i / 8)));
    }
    const auto columns = Planning::SelectColumns(anchors, {}, ledger);
    std::vector<IVec3> committed;
    for (std::size_t i = 0; i < columns.size; ++i) {
        committed.push_back(Chunk::decode_id(columns.ids[i]));
    }
    shield.remember_durable_chunks(committed);
    std::uint64_t reads = 0;
    shield.set_durable_chunk_loader(
        [&](const IVec3& coords) {
            ++reads;
            auto chunk = TransactionChunkAt(coords, 1000, 16);
            chunk->heightmap_data.assign(289, 1.0f);
            chunk->set_state(ChunkState::Idle);
            chunk->set_water_authority();
            return chunk;
        },
        {});
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    water.UpdateRegionalFromSimulation(registry,
                                       anchors,
                                       ledger,
                                       ExecutionSchedule(0, {{0, 0}, {1, 0}, {0, 1}, {1, 1}}),
                                       completed);
    constexpr std::uint64_t funded_bound = 4096 / (2 * 16 * 16 + 4 * 16);
    EXPECT_GT(reads, 0u);
    EXPECT_LE(reads, funded_bound);
    EXPECT_EQ(shield.water_columns_generated(), 0u);
    EXPECT_EQ(water.regional_work().residents_visited,
              Planning::kSimulationRingColumns * anchors.size());
    EXPECT_LE(water.regional_work().total_cells, 4096u);
}

TEST(RegionalWaterAdmission, RequiredColumnsKeepParkingCapacityAheadOfCrests) {
    struct Case {
        bool anchored, sourced;
        std::size_t spare;
        int retained; // 1: required parked, 2: required live, 3: unrelated, 4: crest reserved.
    };
    constexpr std::array cases{Case{true, false, 0, 0},
                               Case{false, true, 0, 0},
                               Case{true, true, 0, 0},
                               Case{true, true, 1, 0},
                               Case{true, true, 0, 1},
                               Case{true, true, 0, 2},
                               Case{true, true, 0, 3},
                               Case{true, true, 1, 4},
                               Case{false, false, 0, 0},
                               Case{false, false, 1, 0}};
    for (const auto& scenario : cases) {
        SCOPED_TRACE(::testing::Message() << scenario.anchored << ',' << scenario.sourced << ','
                                          << scenario.spare << ',' << scenario.retained);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        auto ledger = PlanningLedger({{0, 0}});
        const std::vector<Vec3> anchors =
            scenario.anchored ? std::vector{Vec3(136, 0, 136)} : std::vector<Vec3>{};
        const std::vector<Vec3> sources =
            scenario.sourced ? std::vector{Vec3(248, 0, 56)} : std::vector<Vec3>{};
        const auto required = Planning::SelectColumns(anchors, sources, ledger);
        const std::span required_ids{required.ids.data(), required.size};
        // Include overlaps with both required classes and crest-only ids ahead of the ring.
        std::vector<ChunkID> crests{Chunk::calculate_id({0, 0, 0}),
                                    Chunk::calculate_id({1, 0, 0}),
                                    Chunk::calculate_id({8, 0, 8}),
                                    Chunk::calculate_id({15, 0, 3})};
        std::sort(crests.begin(), crests.end());
        shield.debug_set_waterfall_crest_columns(crests);
        const auto capacity = required.size + scenario.spare + (scenario.retained == 3 ? 1u : 0u);
        // A one-byte limit represents zero slots; a zero-byte limit means unlimited.
        shield.set_parked_bytes_limit(
            std::max(std::size_t{1}, capacity * SHIELD_WorldSystem::kWaterColumnReservationBytes));
        if (scenario.retained == 1 || scenario.retained == 2) {
            ASSERT_FALSE(required_ids.empty());
            const auto coords = Chunk::decode_id(required_ids.front());
            if (scenario.retained == 2) {
                auto chunk = TransactionChunkAt(coords, 0, 16);
                chunk->heightmap_data.assign(289, 1.0f);
                chunk->set_state(ChunkState::Idle);
                chunk->set_water_authority();
                ASSERT_TRUE(shield.adopt_streamed_chunk(chunk));
            }
            ASSERT_NE(shield.resolve_water_column(coords), nullptr);
        } else if (scenario.retained == 3 || scenario.retained == 4) {
            const std::array occupied{scenario.retained == 3 ? Chunk::calculate_id({100, 0, 100})
                                                             : crests.front()};
            ASSERT_TRUE(shield.reserve_water_columns(occupied));
        }
        entt::registry registry;
        for (const auto& position : sources) {
            const auto entity = registry.create();
            registry.emplace<Components::TransformComponent>(entity).position = position;
            registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 1.0f;
        }
        std::size_t initialized = 0, optional_reservations = 0;
        // Even cadence cursor service covers the bounded candidate ring within two rotations.
        const auto tick_bound = 2 * (required.size + crests.size()) + 2;
        for (std::uint64_t tick = 1; tick <= tick_bound; ++tick) {
            const auto schedule = ledger.schedule(WorldClock(tick));
            std::vector<world::RegionWork> completed;
            ASSERT_NO_THROW(
                water.UpdateRegionalFromSimulation(registry, anchors, ledger, schedule, completed));
            initialized = 0;
            for (const auto id : required_ids) {
                const auto chunk = shield.find_authoritative_chunk(Chunk::decode_id(id));
                if (chunk && chunk->has_complete_water_state()) {
                    ++initialized;
                }
            }
            optional_reservations = 0;
            for (const auto id : crests) {
                if (!std::binary_search(required_ids.begin(), required_ids.end(), id) &&
                    shield.has_water_column_reservation(id)) {
                    ++optional_reservations;
                }
            }
            EXPECT_LE(optional_reservations, scenario.spare);
            EXPECT_LE(water.regional_work().residents_visited, required.size + crests.size());
            if (initialized == required.size && optional_reservations == scenario.spare) {
                break;
            }
        }
        EXPECT_EQ(initialized, required.size);
        EXPECT_EQ(optional_reservations, scenario.spare);
        EXPECT_FALSE(shield.persistence_save_requested());
        for (const auto id : required_ids) {
            EXPECT_TRUE(shield.has_water_column_reservation(id));
        }
    }
}

TEST(RegionalWaterAdmission, CrestFundingIsIdenticalAcrossAmpleParkingLimits) {
    std::array<WaterSystem::RegionalWork, 8> expected_work{};
    std::array<std::string, 8> expected_ledgers{}, expected_water{};
    for (const std::size_t limit :
         {std::size_t{27} * SHIELD_WorldSystem::kWaterColumnReservationBytes,
          std::size_t{256} * 1024 * 1024,
          std::size_t{0}}) {
        SCOPED_TRACE(limit);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        shield.set_parked_bytes_limit(limit);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        const std::array anchors{Vec3(136, 0, 136)};
        shield.debug_set_waterfall_crest_columns(
            {Chunk::calculate_id({0, 0, 0}), Chunk::calculate_id({1, 0, 0})});
        auto ledger = PlanningLedger({{0, 0}});
        entt::registry registry;
        for (std::size_t step = 0; step < expected_work.size(); ++step) {
            const auto schedule = ledger.schedule(WorldClock(step + 1));
            std::vector<world::RegionWork> completed;
            water.UpdateRegionalFromSimulation(registry, anchors, ledger, schedule, completed);
            std::string saved_water;
            for (const auto& chunk : shield.snapshot_parked_chunks()) {
                saved_water += Persistence::SerializeChunkAuthoritySnapshotJson(*chunk);
            }
            if (limit == 27 * SHIELD_WorldSystem::kWaterColumnReservationBytes) {
                expected_work[step] = water.regional_work();
                expected_ledgers[step] = ledger.encode();
                expected_water[step] = saved_water;
            } else {
                EXPECT_EQ(water.regional_work(), expected_work[step]);
                EXPECT_EQ(ledger.encode(), expected_ledgers[step]);
                EXPECT_EQ(saved_water, expected_water[step]);
            }
        }
        for (const auto id : shield.waterfall_crest_columns()) {
            const auto chunk = shield.find_authoritative_chunk(Chunk::decode_id(id));
            ASSERT_NE(chunk, nullptr);
            EXPECT_TRUE(chunk->has_complete_water_state());
        }
    }
}

TEST(RegionalWaterAdmission, ReservationHeadroomIsReadOnlyBoundedAndSaturatesUnderPressure) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    shield.set_parked_bytes_limit(3 * SHIELD_WorldSystem::kWaterColumnReservationBytes);
    const auto first = Chunk::calculate_id({0, 0, 0});
    const auto second = Chunk::calculate_id({1, 0, 0});
    const auto third = Chunk::calculate_id({2, 0, 0});
    const std::array required{first, second};
    const std::array occupied{first, third};
    EXPECT_EQ(shield.water_column_reservation_headroom({}), 3u);
    EXPECT_EQ(shield.water_column_reservation_headroom(required), 1u);
    EXPECT_FALSE(shield.has_water_column_reservation(first));
    ASSERT_TRUE(shield.reserve_water_columns(occupied));
    EXPECT_EQ(shield.water_column_reservation_headroom(required), 0u);
    EXPECT_TRUE(shield.has_water_column_reservation(first));
    EXPECT_FALSE(shield.has_water_column_reservation(second));
    EXPECT_FALSE(shield.persistence_save_requested());
    shield.set_parked_bytes_limit(1);
    EXPECT_EQ(shield.water_column_reservation_headroom(required), 0u);
    const std::array reversed{second, first};
    const std::array duplicate{first, first};
    const std::vector<ChunkID> oversized(Planning::kMaxSimulationColumns + 1, first);
    EXPECT_THROW(static_cast<void>(shield.water_column_reservation_headroom(reversed)),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(shield.water_column_reservation_headroom(duplicate)),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(shield.water_column_reservation_headroom(oversized)),
                 std::invalid_argument);
    std::array<ChunkID, Planning::kMaxSimulationColumns> maximum{};
    for (std::size_t index = 0; index < maximum.size(); ++index) {
        maximum[index] = Chunk::calculate_id({static_cast<int>(index), 0, 0});
    }
    EXPECT_EQ(shield.water_column_reservation_headroom(maximum), 0u);
    EXPECT_FALSE(shield.persistence_save_requested());
    EXPECT_TRUE(shield.reserve_water_columns(occupied));
}

TEST(RegionalWaterAdmission, ParkingPressureDiscardsAllFundingAndAllowsSameTickRetry) {
    for (const bool partial : {false, true}) {
        SCOPED_TRACE(partial);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        shield.debug_set_waterfall_crest_columns({Chunk::calculate_id({5, 0, 0})});
        shield.set_parked_bytes_limit(partial ? SHIELD_WorldSystem::kWaterColumnReservationBytes
                                              : 1);
        const std::array occupied{Chunk::calculate_id({100, 0, 0})};
        if (partial) {
            ASSERT_TRUE(shield.reserve_water_columns(occupied));
        }
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        auto ledger = PlanningLedger({{0, 0}});
        ledger.set_water_cursor({0, 0}, 4);
        ASSERT_TRUE(ledger.set_water_debts({{{0, 0}, 17}}));
        const auto before = ledger.encode();
        const auto before_work = water.regional_work();
        const auto generated = shield.water_columns_generated();
        const std::array anchors{Vec3(40, 0, 40)};
        entt::registry registry;
        std::vector<world::RegionWork> completed{{.key = {0, 0}, .water_cells = 23}};
        const auto before_completed = CompletionBytes(completed);
        water.UpdateRegionalFromSimulation(
            registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
        EXPECT_EQ(ledger.encode(), before);
        EXPECT_EQ(CompletionBytes(completed), before_completed);
        EXPECT_EQ(water.regional_work(), before_work);
        EXPECT_TRUE(shield.persistence_save_requested());
        EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
        EXPECT_EQ(shield.parking_status().parked_bytes, 0u);
        EXPECT_EQ(shield.water_columns_generated(), generated);
        shield.discard_unclaimed_water_columns({}, occupied);
        shield.set_parked_bytes_limit(0);
        water.UpdateRegionalFromSimulation(
            registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
        EXPECT_EQ(water.regional_work().visits.size(), 7u);
        EXPECT_NE(ledger.encode(), before);
    }
}

TEST(RegionalWaterAdmission, LatePayloadRefusalDiscardsEarlierUnclaimedColumns) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}});
    const std::array anchors{Vec3(40, 0, 40)};
    const auto columns = Planning::SelectColumns(anchors, {}, ledger);
    ASSERT_GE(columns.size, 2u);
    const auto bad = TransactionChunkAt(Chunk::decode_id(columns.ids[1]), 1000, 16);
    bad->heightmap_data.assign(289, 1.0f);
    bad->set_water_authority();
    bad->water_edge_flux.pop_back();
    const auto before_bad = TransactionBytes(*bad);
    shield.remember_durable_chunks({bad->get_coords()});
    shield.set_durable_chunk_loader([&](const IVec3&) { return bad; }, {});
    const auto before = ledger.encode();
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    EXPECT_THROW(water.UpdateRegionalFromSimulation(
                     registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                 std::invalid_argument);
    EXPECT_EQ(shield.water_columns_generated(), 1u);
    EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
    EXPECT_EQ(shield.parking_status().parked_bytes, 0u);
    EXPECT_EQ(TransactionBytes(*bad), before_bad);
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_TRUE(completed.empty());
    EXPECT_TRUE(water.regional_work().visits.empty());
}

TEST(RegionalWaterAdmission, InvalidContextRefusesBeforeReadingOrPublishing) {
    for (int fault = 0; fault < 10; ++fault) {
        SCOPED_TRACE(fault);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, fault == 0 ? nullptr : &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(fault != 1);
        water.SetRegionalScheduling(true);
        auto ledger = PlanningLedger({{0, 0}});
        auto schedule = ExecutionSchedule(0, {{0, 0}});
        if (fault == 2) {
            shield.remember_durable_chunks({IVec3(0)});
            shield.set_durable_chunk_loader(
                [](const IVec3&) -> std::shared_ptr<Chunk> {
                    throw std::runtime_error("unavailable committed water");
                },
                {});
            EXPECT_THROW(shield.resolve_water_column(IVec3(0)), std::invalid_argument);
            ASSERT_TRUE(shield.durable_read_failed());
        } else if (fault == 3) {
            schedule.tick = 1;
        } else if (fault == 4) {
            water.SetSimResolution(2);
        } else if (fault == 5) {
            water.SetHydrology(true, -1, 0);
        } else if (fault == 6) {
            water.SetHydrology(true, 0, -1);
        } else if (fault == 7) {
            water.SetWeatherRain(nullptr, -1);
        } else if (fault == 8) {
            schedule.due.resize(ActiveRegionLedger::kMaxRegions + 1);
        } else if (fault == 9) {
            schedule.due.push_back({0, 0});
        }
        const auto before = ledger.encode();
        const auto before_work = water.regional_work();
        entt::registry registry;
        std::vector<world::RegionWork> completed{{.key = {0, 0}, .water_cells = 23}};
        const auto before_completed = CompletionBytes(completed);
        const std::array anchors{Vec3(40, 0, 40)};
        EXPECT_THROW(
            water.UpdateRegionalFromSimulation(registry, anchors, ledger, schedule, completed),
            std::invalid_argument);
        EXPECT_EQ(ledger.encode(), before);
        EXPECT_EQ(CompletionBytes(completed), before_completed);
        EXPECT_EQ(water.regional_work(), before_work);
        EXPECT_EQ(shield.water_columns_generated(), 0u);
        EXPECT_TRUE(shield.snapshot_authoritative_chunks().empty());
    }
}

TEST(RegionalWaterAdmission, FilteredSourceComponentsStillObeyTheTraversalCap) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    water.SetRegionalScheduling(true);
    auto ledger = PlanningLedger({{0, 0}});
    const auto before = ledger.encode();
    entt::registry registry;
    entt::entity extra = entt::null;
    for (std::size_t i = 0; i <= Planning::kMaxSimulationSources; ++i) {
        extra = registry.create();
        registry.emplace<Components::FlowingWaterSourceComponent>(extra);
    }
    std::vector<world::RegionWork> completed;
    EXPECT_THROW(water.UpdateRegionalFromSimulation(
                     registry, {}, ledger, ExecutionSchedule(0, {{0, 0}}), completed),
                 std::invalid_argument);
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_TRUE(completed.empty());
    EXPECT_EQ(shield.water_columns_generated(), 0u);
    registry.destroy(extra);
    EXPECT_NO_THROW(water.UpdateRegionalFromSimulation(
        registry, {}, ledger, ExecutionSchedule(0, {{0, 0}}), completed));
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_TRUE(completed.empty());
    EXPECT_EQ(shield.water_columns_generated(), 0u);
}

TEST(RegionalWaterAdmission, DisabledAndPausedCallsPreserveExistingWaterAndSaveBytes) {
    for (const bool paused : {false, true}) {
        SCOPED_TRACE(paused);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        const auto chunk = TransactionChunk(0);
        chunk->set_water_authority();
        ASSERT_TRUE(shield.adopt_streamed_chunk(chunk));
        water.SetRegionalScheduling(paused);
        water.SetBootPaused(paused);
        auto ledger = PlanningLedger({{0, 0}});
        const auto before = ledger.encode();
        const auto bytes = TransactionBytes(*chunk);
        const auto saved = Persistence::SerializeChunkAuthoritySnapshotJson(*chunk);
        const auto work = water.regional_work();
        entt::registry registry;
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position = Vec3(40, 0, 40);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = -1.0f;
        const std::array anchors{Vec3(40, 0, 40)};
        std::vector<world::RegionWork> completed{{.key = {0, 0}, .water_cells = 23}};
        const auto completion = CompletionBytes(completed);
        water.UpdateRegionalFromSimulation(
            registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
        EXPECT_EQ(ledger.encode(), before);
        EXPECT_EQ(TransactionBytes(*chunk), bytes);
        EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*chunk), saved);
        EXPECT_EQ(CompletionBytes(completed), completion);
        EXPECT_EQ(water.regional_work(), work);
        EXPECT_EQ(water.debug_sources_seen(), 0);
        EXPECT_EQ(water.debug_source_injected_mm(), 0);
        EXPECT_EQ(shield.water_columns_generated(), 0u);
    }
}

TEST(RegionalWaterAdmission, SleepingResizedSavedColumnsHaveTheSameColdAndRestoredEligibility) {
    std::string expected_water;
    std::string expected_ledger;
    for (const bool restored : {false, true}) {
        SCOPED_TRACE(restored);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        auto chunk = TransactionChunkAt({0, 0, 0}, 1000, 4);
        chunk->heightmap_data.assign(289, 1.0f);
        chunk->set_state(ChunkState::Idle);
        chunk->set_water_authority();
        chunk->is_water_sleeping.store(true);
        chunk->ticks_below_threshold = 120;
        shield.remember_durable_chunks({{0, 0, 0}});
        shield.set_durable_chunk_loader([&](const IVec3&) { return chunk; }, {});
        if (restored) {
            ASSERT_TRUE(shield.restore_authoritative_chunk({0, 0, 0}));
        }
        // Restoration leaves the saved grid intact until funded preparation.
        EXPECT_EQ(chunk->current_water_resolution.load(), 4);
        auto ledger = PlanningLedger({{0, 0}});
        entt::registry registry;
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position = Vec3(8, 0, 8);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
        std::vector<world::RegionWork> completed;
        water.UpdateRegionalFromSimulation(
            registry, {}, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
        EXPECT_EQ(water.regional_work().visits, std::vector<ChunkID>{chunk->get_id()});
        EXPECT_EQ(water.regional_work().preparation_cells, 256u);
        EXPECT_EQ(water.regional_work().water_cells, 256u);
        EXPECT_EQ(water.regional_work().total_cells, 512u);
        ASSERT_EQ(completed.size(), 1u);
        EXPECT_EQ(completed.front().key, (RegionKey{0, 0}));
        EXPECT_EQ(completed.front().water_cells, 256u);
        EXPECT_EQ(chunk->current_water_resolution.load(), 16);
        EXPECT_TRUE(chunk->is_water_sleeping.load());
        const auto saved = Persistence::SerializeChunkAuthoritySnapshotJson(*chunk);
        if (restored) {
            EXPECT_EQ(saved, expected_water);
            EXPECT_EQ(ledger.encode(), expected_ledger);
        } else {
            expected_water = saved;
            expected_ledger = ledger.encode();
        }
    }
}

TEST(RegionalWaterAdmission, OffSavedColumnsPreserveRetainedWaterAndDoNotAbortFundedNeighbors) {
    for (const int disabled_x : {0, 32}) {
        for (int entry = 0; entry < 3; ++entry) {
            SCOPED_TRACE(::testing::Message() << disabled_x << ',' << entry);
            SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
            WaterSystem water(nullptr, &shield);
            shield.SetWaterSystem(&water);
            shield.set_durable_residency(true);
            water.SetRegionalScheduling(true);
            water.SetSimResolution(8);
            water.SetHydrology(true, 1, 0);
            const auto disabled = TransactionChunk(disabled_x);
            const auto enabled = TransactionChunk(disabled_x == 0 ? 1 : 31);
            const std::array chunks{disabled, enabled};
            for (const auto& chunk : chunks) {
                chunk->heightmap_data.assign(289, 1.0f);
                chunk->set_state(ChunkState::Idle);
                chunk->set_water_authority();
            }
            ASSERT_TRUE(water.ResizeSimulationGrid(*disabled, WaterDetailLevel::Off));
            ASSERT_FALSE(disabled->water_depth_mm.empty());
            ASSERT_FALSE(disabled->has_water_sim.load());
            ASSERT_EQ(disabled->current_water_resolution.load(), 0);
            const auto before = TransactionBytes(*disabled);
            const auto saved = Persistence::SerializeChunkAuthoritySnapshotJson(*disabled);
            shield.remember_durable_chunks({disabled->get_coords(), enabled->get_coords()});
            shield.set_durable_chunk_loader(
                [&](const IVec3& coords) { return coords.x == disabled_x ? disabled : enabled; },
                {});
            if (entry == 1) {
                for (const auto& chunk : chunks) {
                    ASSERT_TRUE(shield.restore_authoritative_chunk(chunk->get_coords()));
                }
            }
            auto ledger = PlanningLedger({{0, 0}, {1, 0}});
            entt::registry registry;
            for (const auto& chunk : chunks) {
                const auto entity = registry.create();
                registry.emplace<Components::TransformComponent>(entity).position =
                    Vec3(static_cast<float>(chunk->get_coords().x * CHUNK_SIZE_X + 8), 0, 8);
                registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 1.0f;
            }
            const auto mass = Mass(*enabled);
            std::vector<world::RegionWork> completed;
            const auto schedule = ExecutionSchedule(0, {{0, 0}, {1, 0}});
            if (entry == 2) {
                ASSERT_NO_THROW(
                    water.UpdateRegional(registry, chunks, ledger, schedule, completed, 320));
            } else {
                ASSERT_NO_THROW(water.UpdateRegionalFromSimulation(
                    registry, {}, ledger, schedule, completed, 320));
            }
            EXPECT_EQ(water.regional_work().visits, std::vector<ChunkID>{enabled->get_id()});
            EXPECT_EQ(water.regional_work().participants_visited, 1u);
            EXPECT_GT(Mass(*enabled), mass);
            EXPECT_FALSE(completed.empty());
            EXPECT_EQ(TransactionBytes(*disabled), before);
            EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*disabled), saved);
            EXPECT_FALSE(shield.durable_read_failed());
        }
    }
}

} // namespace

namespace {
TEST(RegionalWaterAdmission, LiveUnclaimedCleanupCannotRecycleReservationCapacity) {
    for (int cleanup = 0; cleanup < 4; ++cleanup) {
        SCOPED_TRACE(cleanup);
        SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        shield.set_parked_bytes_limit(2 * SHIELD_WorldSystem::kWaterColumnReservationBytes);
        std::array<std::shared_ptr<Chunk>, 4> chunks;
        for (std::size_t index = 0; index < chunks.size(); ++index) {
            auto chunk = std::make_shared<Chunk>(IVec3(static_cast<int>(index), 0, 0));
            chunk->sdf_data.resize(17u * 17u * 17u);
            chunk->heightmap_data.resize(17u * 17u);
            chunk->set_state(ChunkState::Idle);
            ASSERT_TRUE(shield.adopt_streamed_chunk(chunk));
            chunks[index] = chunk;
        }
        for (int repeat = 0; repeat < 3; ++repeat) {
            for (std::size_t index = 0; index < chunks.size(); ++index) {
                const auto& chunk = chunks[index];
                EXPECT_EQ(shield.resolve_water_column(chunk->get_coords()),
                          index < 2 ? chunk : nullptr);
                const std::array ids{chunk->get_id()};
                const std::array candidates{chunk};
                if (cleanup == 0) {
                    shield.discard_unclaimed_water_columns(candidates);
                } else if (cleanup == 1) {
                    shield.discard_unclaimed_water_columns({}, ids);
                } else if (cleanup == 2) {
                    shield.discard_unclaimed_water_columns(candidates, ids);
                } else {
                    const std::array stale{std::make_shared<Chunk>(chunk->get_coords()),
                                           std::shared_ptr<Chunk>{}};
                    shield.discard_unclaimed_water_columns(stale, ids);
                }
                EXPECT_EQ(shield.find_streamed_chunk(chunk->get_coords()), chunk);
            }
        }
        const std::array next{chunks[2]->get_id()};
        chunks[0]->set_state(ChunkState::Loading);
        const std::array loading{chunks[0]};
        const std::array loading_ids{chunks[0]->get_id()};
        shield.discard_unclaimed_water_columns(loading, loading_ids);
        EXPECT_FALSE(shield.reserve_water_columns(next));
        chunks[0]->set_state(ChunkState::Idle);
        shield.note_persistence_outcome(false);
        EXPECT_FALSE(shield.reserve_water_columns(next));
        shield.note_persistence_outcome(true);
        EXPECT_FALSE(shield.reserve_water_columns(next)); // No committed record yet.
        shield.remember_durable_chunks({chunks[0]->get_coords()});
        chunks[0]->mark_water_state_dirty();
        shield.note_persistence_outcome(true);
        EXPECT_FALSE(shield.reserve_water_columns(next));
        chunks[0]->clear_voxel_data_dirty();
        chunks[0]->clear_water_state_dirty();
        shield.note_persistence_outcome(true);
        EXPECT_TRUE(shield.reserve_water_columns(next));
        EXPECT_EQ(shield.find_streamed_chunk({0, 0, 0}), chunks[0]);
        shield.clear_world(nullptr);
        const std::array retired{chunks[3]->get_id()};
        EXPECT_TRUE(shield.reserve_water_columns(retired));
    }
}

TEST(RegionalWaterAdmission, ParkedRetirementReleasesReservationsWithoutASaveOutcome) {
    for (const bool committed : {false, true}) {
        SCOPED_TRACE(committed);
        SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
        const auto chunk = shield.resolve_water_column({0, 0, 0});
        ASSERT_NE(chunk, nullptr);
        const std::array next{Chunk::calculate_id({1, 0, 0})};
        EXPECT_FALSE(shield.reserve_water_columns(next));
        if (committed) {
            shield.remember_durable_chunks({{0, 0, 0}});
            shield.set_durable_chunk_loader([&](const IVec3&) { return chunk; }, {});
            chunk->clear_voxel_data_dirty();
            chunk->clear_water_state_dirty();
            shield.release_clean_parked_chunks();
        } else {
            const std::array candidates{chunk};
            shield.discard_unclaimed_water_columns(candidates);
        }
        EXPECT_TRUE(shield.snapshot_parked_chunks().empty());
        EXPECT_EQ(shield.find_streamed_chunk({0, 0, 0}), nullptr);
        EXPECT_TRUE(shield.reserve_water_columns(next));
    }
}

TEST(RegionalWaterAdmission, ReservationsAreBoundedAtomicAndReleasedOnlyAfterCommittedSave) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
    const auto first_id = Chunk::calculate_id({0, 0, 0});
    const auto next_id = Chunk::calculate_id({1, 0, 0});
    const std::array duplicate{first_id, first_id};
    const std::array next{next_id};
    const std::array invalid{Chunk::calculate_id({0, 1, 0})};
    const std::vector<ChunkID> oversized(Planning::kMaxSimulationColumns + 1, first_id);
    EXPECT_THROW(shield.reserve_water_columns(oversized), std::invalid_argument);
    EXPECT_THROW(shield.reserve_water_columns(invalid), std::invalid_argument);
    EXPECT_TRUE(shield.reserve_water_columns({}));
    ASSERT_TRUE(shield.reserve_water_columns(duplicate));
    EXPECT_FALSE(shield.reserve_water_columns(next));
    auto chunk = shield.resolve_water_column({0, 0, 0});
    ASSERT_NE(chunk, nullptr);
    water.InitializeGeneratedWater(*chunk);
    chunk->set_water_authority();
    chunk->mark_water_state_dirty();
    const std::array candidates{chunk};
    shield.discard_unclaimed_water_columns(candidates);
    EXPECT_FALSE(shield.reserve_water_columns(next)); // Admission cleanup cannot release authority.
    shield.note_persistence_outcome(false);
    EXPECT_FALSE(shield.reserve_water_columns(next));
    shield.note_persistence_outcome(true);
    EXPECT_FALSE(shield.reserve_water_columns(next)); // Not committed yet.
    shield.remember_durable_chunks({{0, 0, 0}});
    shield.note_persistence_outcome(true);
    EXPECT_FALSE(shield.reserve_water_columns(next)); // Changed since serialization.
    chunk->clear_water_state_dirty();
    chunk->clear_voxel_data_dirty();
    shield.note_persistence_outcome(true);
    EXPECT_TRUE(shield.reserve_water_columns(next));
    // Rollback also releases a reservation whose terrain resolution never completed.
    shield.discard_unclaimed_water_columns({}, next);
    const std::array first{first_id};
    EXPECT_TRUE(shield.reserve_water_columns(first));
    EXPECT_EQ(shield.find_authoritative_chunk({0, 0, 0}), chunk);
}

TEST(RegionalWaterAdmission, OneColumnCapacityFundsOneParticipantWithoutFaultOrExtraTerrain) {
    SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
    water.SetRegionalScheduling(true);
    water.SetSimResolution(16);
    auto ledger = PlanningLedger({{0, 0}});
    entt::registry registry;
    std::vector<world::RegionWork> completed;
    const std::array anchors{Vec3(40, 0, 40)};
    EXPECT_EQ(shield.water_column_capacity(), 1u);
    water.UpdateRegionalFromSimulation(
        registry, anchors, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
    EXPECT_EQ(water.regional_work().visits.size(), 1u);
    EXPECT_EQ(shield.water_columns_generated(), 1u);
    EXPECT_LE(water.regional_work().total_cells, 2u * 16 * 16 + 4 * 16);
}

TEST(RegionalWaterAdmission, FullParkingRefusesBeforeGenerationAndRollsBackOnlyNewReservations) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
    water.SetSimResolution(16);
    for (int x = 0; x < 2; ++x) {
        const auto chunk = shield.resolve_water_column({x, 0, 0});
        ASSERT_NE(chunk, nullptr);
        water.InitializeGeneratedWater(*chunk);
        chunk->set_water_authority();
        chunk->clear_water_state_dirty();
        chunk->clear_voxel_data_dirty();
        shield.remember_durable_chunks({{x, 0, 0}});
        shield.note_persistence_outcome(true);
    }
    const auto parked_before = shield.parking_status().parked_bytes;
    const auto generated_before = shield.water_columns_generated();
    for (int retry = 0; retry < 3; ++retry) {
        EXPECT_EQ(shield.resolve_water_column({2, 0, 0}), nullptr);
        EXPECT_EQ(shield.water_columns_generated(), generated_before);
    }
    EXPECT_EQ(shield.find_streamed_chunk({2, 0, 0}), nullptr);
    EXPECT_TRUE(shield.persistence_save_requested());
    EXPECT_EQ(shield.parking_status().parked_bytes, parked_before);
    EXPECT_LE(parked_before, SHIELD_WorldSystem::kWaterColumnReservationBytes);
    EXPECT_EQ(shield.snapshot_parked_chunks().size(), 2u);
    const std::array reserved{Chunk::calculate_id({3, 0, 0})};
    ASSERT_TRUE(shield.reserve_water_columns(reserved)); // Refusal did not leak the third id.
    EXPECT_EQ(shield.resolve_water_column({3, 0, 0}), nullptr);
    const std::array another{Chunk::calculate_id({4, 0, 0})};
    EXPECT_FALSE(shield.reserve_water_columns(another)); // An earlier reservation is retained.
    shield.discard_unclaimed_water_columns({}, reserved);
    EXPECT_TRUE(shield.reserve_water_columns(another));
}

TEST(RegionalWaterAdmission, ReservationPressureIsIndependentOfResidentCandidates) {
    for (int cache_state = 0; cache_state < 4; ++cache_state) {
        SCOPED_TRACE(cache_state);
        SHIELD_WorldSystem shield(nullptr, nullptr, AdmissionTerrainParams(), 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
        const std::array occupied{Chunk::calculate_id({100, 0, 0})};
        ASSERT_TRUE(shield.reserve_water_columns(occupied));
        std::shared_ptr<Chunk> cache;
        if (cache_state != 0) {
            cache = cache_state == 3 ? TransactionChunk(0) : std::make_shared<Chunk>(IVec3(0));
            if (cache_state == 2) {
                shield.GenerateChunkData(*cache);
            }
            if (cache_state == 3) {
                cache->set_water_authority();
            }
            cache->set_state(cache_state == 1 ? ChunkState::Loading : ChunkState::Idle);
            ASSERT_TRUE(shield.adopt_streamed_chunk(cache));
        }
        const auto bytes = cache ? TransactionBytes(*cache) : std::string{};
        water.SetRegionalScheduling(true);
        water.SetSimResolution(16);
        auto ledger = PlanningLedger({{0, 0}});
        const auto before = ledger.encode();
        entt::registry registry;
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position = Vec3(8, 0, 8);
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 0.0f;
        std::vector<world::RegionWork> completed;
        water.UpdateRegionalFromSimulation(
            registry, {}, ledger, ExecutionSchedule(0, {{0, 0}}), completed);
        EXPECT_EQ(ledger.encode(), before);
        EXPECT_EQ(shield.find_streamed_chunk({0, 0, 0}), cache);
        if (cache) {
            EXPECT_EQ(TransactionBytes(*cache), bytes);
        }
        EXPECT_TRUE(shield.persistence_save_requested());
        EXPECT_TRUE(completed.empty());
        EXPECT_TRUE(water.regional_work().visits.empty());
        EXPECT_EQ(shield.water_columns_generated(), 0u);
    }
}

TEST(RegionalWaterAdmission,
     DirectCapacityRefusalDoesNotInspectCommittedPayloadOrLoseReservations) {
    for (int payload = 0; payload < 4; ++payload) {
        SCOPED_TRACE(payload);
        SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 777);
        WaterSystem water(nullptr, &shield);
        shield.SetWaterSystem(&water);
        shield.set_durable_residency(true);
        shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
        const std::array occupied{Chunk::calculate_id({100, 0, 0})};
        const std::array target{Chunk::calculate_id({0, 0, 0})};
        ASSERT_TRUE(shield.reserve_water_columns(occupied));
        shield.remember_durable_chunks({IVec3(0)});
        std::size_t reads = 0, faults = 0;
        shield.set_durable_chunk_loader(
            [&](const IVec3& coords) -> std::shared_ptr<Chunk> {
                ++reads;
                if (payload == 0) {
                    throw std::runtime_error("unavailable committed water");
                }
                if (payload == 1) {
                    return nullptr;
                }
                auto chunk = TransactionChunkAt(coords);
                chunk->heightmap_data.assign(289, 1.0f);
                chunk->set_water_authority();
                if (payload == 2) {
                    chunk->water_edge_flux.pop_back();
                }
                return chunk;
            },
            [&](const std::string&) { ++faults; });
        EXPECT_EQ(shield.resolve_water_column(IVec3(0)), nullptr);
        EXPECT_EQ(reads, 0u);
        EXPECT_EQ(faults, 0u);
        EXPECT_FALSE(shield.durable_read_failed());
        EXPECT_EQ(shield.water_columns_generated(), 0u);
        EXPECT_TRUE(shield.snapshot_parked_chunks().empty());
        EXPECT_TRUE(shield.persistence_save_requested());
        EXPECT_TRUE(shield.reserve_water_columns(occupied));
        EXPECT_FALSE(shield.reserve_water_columns(target));
        shield.discard_unclaimed_water_columns({}, occupied);
        EXPECT_TRUE(shield.reserve_water_columns(target));
    }
}

TEST(RegionalWaterAdmission, InspectionRefusalsRollBackOnlyTheCallsNewReservation) {
    for (const bool reserved : {false, true}) {
        for (int refusal = 0; refusal < 5; ++refusal) {
            SCOPED_TRACE(::testing::Message() << reserved << ',' << refusal);
            SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 777);
            WaterSystem water(nullptr, &shield);
            shield.SetWaterSystem(&water);
            shield.set_durable_residency(true);
            shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
            const std::array target{Chunk::calculate_id(IVec3(0))};
            const std::array next{Chunk::calculate_id({1, 0, 0})};
            if (reserved) {
                ASSERT_TRUE(shield.reserve_water_columns(target));
            }
            if (refusal < 3) {
                auto chunk = TransactionChunk(0);
                chunk->set_state(refusal == 0 ? ChunkState::Loading : ChunkState::Idle);
                if (refusal == 0) {
                    // An authority-free loading column reads its committed copy; only an
                    // authority-bearing one must refuse while it is still loading.
                    chunk->set_water_authority();
                } else if (refusal == 1) {
                    chunk->set_water_authority();
                    chunk->water_edge_flux.pop_back();
                } else if (refusal == 2) {
                    chunk->mark_water_state_dirty(); // Requires legacy migration.
                }
                ASSERT_TRUE(shield.adopt_streamed_chunk(chunk));
            } else {
                shield.remember_durable_chunks({IVec3(0)});
                shield.set_durable_chunk_loader(
                    [&](const IVec3&) -> std::shared_ptr<Chunk> {
                        if (refusal == 3) {
                            throw std::runtime_error("unavailable committed water");
                        }
                        return nullptr;
                    },
                    {});
            }
            EXPECT_THROW(shield.resolve_water_column(IVec3(0)), std::invalid_argument);
            EXPECT_EQ(shield.reserve_water_columns(next), !reserved);
            EXPECT_EQ(shield.water_columns_generated(), 0u);
        }
    }
}

TEST(RegionalWaterAdmission, ExistingReservationsSurviveLimitReductionAndLoadingSaveBoundaries) {
    SHIELD_WorldSystem shield(nullptr, nullptr, TerrainGenParams{}, 777);
    WaterSystem water(nullptr, &shield);
    shield.SetWaterSystem(&water);
    shield.set_durable_residency(true);
    shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
    const std::array first{Chunk::calculate_id({0, 0, 0})};
    const std::array next{Chunk::calculate_id({1, 0, 0})};
    ASSERT_TRUE(shield.reserve_water_columns(first));
    shield.set_parked_bytes_limit(1);
    EXPECT_TRUE(shield.reserve_water_columns(first));
    EXPECT_FALSE(shield.reserve_water_columns(next));
    shield.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
    const auto loading = std::make_shared<Chunk>(IVec3(0));
    ASSERT_TRUE(shield.adopt_streamed_chunk(loading));
    loading->set_state(ChunkState::Loading);
    shield.remember_durable_chunks({{0, 0, 0}});
    shield.note_persistence_outcome(true);
    EXPECT_FALSE(shield.reserve_water_columns(next));
    loading->set_state(ChunkState::Idle);
    loading->clear_voxel_data_dirty();
    loading->clear_water_state_dirty();
    shield.note_persistence_outcome(true);
    EXPECT_TRUE(shield.reserve_water_columns(next));
}

} // namespace
