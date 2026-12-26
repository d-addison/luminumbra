// World-wide scatter of trees, rocks and bushes (WorldScatter) and the streaming of
// its cells into a registry (WorldScatterStreamer). No GL. Only the kit rock tests use a
// world system.

#include "../fixtures/TerrainFixtureParams.h"
#include "GroundDressing.h"
#include "WorldScatter.h"
#include "WorldScatterStreamer.h"
#include "core/TimelapseVista.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WildTrees.h"
#include "luminumbra_common/world/RockField.h"
#include "luminumbra_common/world/RockSites.h"
#include "luminumbra_common/world/TerrainSpawn.h"
#include "rendering/ImpostorCoverage.h"
#include "rendering/LandmarkVolumes.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace Luminumbra::Client;
namespace C = Luminumbra::Components;

constexpr std::array kLayers{ScatterLayer::Tree, ScatterLayer::Rock, ScatterLayer::Bush};

float RollingHeight(float x, float z) {
    return 10.0f + std::sin(x * 0.05f) * 3.0f + std::cos(z * 0.07f) * 2.0f;
}

ScatterQueries SyntheticQueries() {
    ScatterQueries q;
    q.terrain_height = RollingHeight;
    q.water_level = [](float, float) {
        return 0.0f;
    };
    q.density_at = [](float x, float y, float z) {
        return y - RollingHeight(x, z);
    };
    q.vegetation_density = [](float, float) {
        return 0.6f;
    };
    return q;
}

ScatterQueries FlatQueries(float height = 10.0f) {
    auto q = SyntheticQueries();
    q.terrain_height = [height](float, float) {
        return height;
    };
    q.density_at = [height](float, float y, float) {
        return y - height;
    };
    return q;
}

// The shipped habitat rules, with one stone and one shrub. They place nothing where the
// queries name no biome.
const Luminumbra::World::BiomeTable& ShippedBiomes() {
    static const auto table = Luminumbra::World::BiomeTable::Load(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/atlas_biomes.json");
    return table;
}
const GroundDressing& ShippedDressing(std::uint32_t stone, std::uint32_t shrub) {
    static const auto dressing = [&] {
        GroundDressing::Parts parts;
        for (int i = 0; i < 8; ++i)
            parts["rock_" + std::to_string(i)] = {stone, 0.3f};
        for (int i = 0; i < 6; ++i)
            parts["bush_" + std::to_string(i)] = {shrub, 0.12f};
        return GroundDressing::Load(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common",
                                    ShippedBiomes(),
                                    std::move(parts),
                                    {});
    }();
    return dressing;
}

ScatterParams SyntheticParams() {
    ScatterParams p;
    p.seed = 1337;
    p.spawn_anchor = {100.0f, -40.0f};
    p.parts = {
        {ScatterLayer::Tree, {{"trunk", 2}, {"branches", 2}, {"leaves", 3}}, 8.0f},
        {ScatterLayer::Rock, {{"rock_0", 1}}, 1.0f},
        {ScatterLayer::Rock, {{"rock_1", 1}}, 1.0f},
        {ScatterLayer::Bush, {{"bush_0", 3}}, 1.0f},
        {ScatterLayer::Dressing, {{"small_rock", 1}}, 1.0f},
        {ScatterLayer::Dressing, {{"small_bush", 3}}, 1.0f},
    };
    p.dressing = [seed = p.seed](ScatterCell cell, const ScatterQueries& queries) {
        return ShippedDressing(4, 5).cell(seed, cell, queries);
    };
    return p;
}

using Values = std::tuple<std::uint32_t, float, float, float, float, float, float, float, float>;
Values Of(const ScatterPlacement& p) {
    return {p.part,
            p.position.x,
            p.position.y,
            p.position.z,
            p.scale.x,
            p.scale.y,
            p.rotation.w,
            p.rotation.y,
            p.settle};
}
std::vector<Values> Of(const std::vector<ScatterPlacement>& placements) {
    std::vector<Values> out;
    for (const auto& p : placements)
        out.push_back(Of(p));
    return out;
}

// The cells of a square block around the origin, in one fixed order.
std::vector<ScatterCell> Block(ScatterLayer layer, int radius = 4) {
    std::vector<ScatterCell> cells;
    for (int z = -radius; z < radius; ++z) {
        for (int x = -radius; x < radius; ++x)
            cells.push_back({layer, x, z});
    }
    return cells;
}
std::vector<ScatterPlacement> All(const WorldScatter& scatter, ScatterLayer layer, int radius = 4) {
    std::vector<ScatterPlacement> out;
    for (const auto& cell : Block(layer, radius)) {
        const auto placements = scatter.cell(cell);
        out.insert(out.end(), placements.begin(), placements.end());
    }
    return out;
}

// `filtered` must be `full` without the placements `drop` names, all else unmoved.
template<typename Drop>
void ExpectOnlyDropped(const std::vector<ScatterPlacement>& full,
                       const std::vector<ScatterPlacement>& filtered,
                       Drop drop) {
    auto expected = full;
    const auto dropped = std::erase_if(expected, drop);
    EXPECT_GT(dropped, 0u);
    EXPECT_FALSE(expected.empty());
    EXPECT_EQ(Of(filtered), Of(expected));
}

TEST(WorldScatter, CellIsAPureFunctionOfSeedAndCell) {
    const WorldScatter first(SyntheticParams(), SyntheticQueries());
    const WorldScatter second(SyntheticParams(), SyntheticQueries());
    auto other_params = SyntheticParams();
    other_params.seed = 1338;
    const WorldScatter other(other_params, SyntheticQueries());
    for (const auto layer : kLayers) {
        SCOPED_TRACE(static_cast<int>(layer));
        auto cells = Block(layer);
        std::map<ScatterCell, std::vector<Values>> forward;
        for (const auto& cell : cells)
            forward[cell] = Of(first.cell(cell));
        // Another visit order, on another instance, and a second visit.
        std::ranges::reverse(cells);
        std::size_t total = 0, changed = 0;
        for (const auto& cell : cells) {
            EXPECT_EQ(Of(second.cell(cell)), forward[cell]);
            EXPECT_EQ(Of(second.cell(cell)), forward[cell]);
            changed += Of(other.cell(cell)) != forward[cell];
            total += forward[cell].size();
        }
        EXPECT_GT(total, 0u);
        EXPECT_GT(changed, cells.size() / 2);
    }
}

TEST(WorldScatter, NeighbouringAndMirroredCellsDiffer) {
    const WorldScatter scatter(SyntheticParams(), FlatQueries());
    for (const auto layer : kLayers) {
        std::set<std::vector<std::pair<float, float>>> layouts;
        for (const auto& cell : Block(layer)) {
            std::vector<std::pair<float, float>> local;
            for (const auto& p : scatter.cell(cell))
                local.emplace_back(p.scale.x, p.scale.y);
            if (!local.empty()) {
                EXPECT_TRUE(layouts.insert(local).second) << cell.x << ',' << cell.z;
            }
        }
        EXPECT_GT(layouts.size(), 8u);
    }
}

TEST(WorldScatter, PlacementsStayInTheirCellAndUnderItsLimit) {
    auto queries = SyntheticQueries();
    // Dense everywhere: steep enough for rocks, and full ground cover.
    queries.vegetation_density = [](float, float) {
        return 1.0f;
    };
    const WorldScatter scatter(SyntheticParams(), queries);
    for (const auto layer : kLayers) {
        std::size_t most = 0;
        for (const auto& cell : Block(layer, 6)) {
            const auto placements = scatter.cell(cell);
            most = std::max(most, placements.size());
            EXPECT_LE(placements.size(), static_cast<std::size_t>(ScatterRule(layer).max_per_cell));
            for (const auto& p : placements) {
                EXPECT_EQ(std::floor(p.position.x / kScatterCellSize), static_cast<float>(cell.x));
                EXPECT_EQ(std::floor(p.position.z / kScatterCellSize), static_cast<float>(cell.z));
                EXPECT_EQ(scatter.parts().at(p.part).layer, layer);
            }
        }
        EXPECT_GT(most, 0u);
    }
}

// A full cell must thin evenly. Dropping the tail would clear its far edge.
TEST(WorldScatter, AFullCellIsThinnedAcrossItsWholeArea) {
    auto queries = FlatQueries();
    queries.vegetation_density = [](float, float) {
        return 1.0f;
    };
    const WorldScatter scatter(SyntheticParams(), queries);
    const auto placements = scatter.cell({ScatterLayer::Bush, 3, 3});
    ASSERT_EQ(placements.size(),
              static_cast<std::size_t>(ScatterRule(ScatterLayer::Bush).max_per_cell));
    std::array<int, 4> bands{};
    for (const auto& p : placements)
        ++bands.at(static_cast<std::size_t>((p.position.z / kScatterCellSize - 3.0f) * 4.0f));
    for (const int band : bands)
        EXPECT_GT(band, 30); // 50 on average
}

TEST(WorldScatter, LayersDoNotMoveEachOther) {
    const WorldScatter all(SyntheticParams(), SyntheticQueries());
    for (const auto layer : kLayers) {
        auto params = SyntheticParams();
        std::erase_if(params.parts, [&](const auto& part) { return part.layer != layer; });
        const WorldScatter alone(params, SyntheticQueries());
        auto expected = All(all, layer);
        const auto actual = All(alone, layer);
        ASSERT_EQ(actual.size(), expected.size());
        for (std::size_t i = 0; i < actual.size(); ++i) {
            EXPECT_EQ(actual[i].position, expected[i].position);
            EXPECT_EQ(actual[i].rotation, expected[i].rotation);
        }
        for (const auto absent : kLayers) {
            if (absent != layer) {
                EXPECT_TRUE(All(alone, absent).empty());
                EXPECT_EQ(alone.meshes_per_placement(absent), 0u);
            }
        }
    }
}

TEST(WorldScatter, BiomeSetsTreeDensityAndTreelessBiomesStayBare) {
    const auto count = [](const std::string& biome, float vegetation) {
        auto params = SyntheticParams();
        params.biome_names = {biome};
        auto queries = FlatQueries();
        queries.biome_id = [](float, float) -> std::uint8_t {
            return 0;
        };
        queries.vegetation_density = [vegetation](float, float) {
            return vegetation;
        };
        return All(WorldScatter(params, queries), ScatterLayer::Tree).size();
    };
    const auto woodland = count("woodland", 0.84f);
    const auto wetland = count("wetland", 0.6f);
    const auto plains = count("plains", 0.6f);
    const auto strand = count("strand", 0.3f);
    EXPECT_GT(woodland, wetland);
    EXPECT_GT(wetland, plains);
    EXPECT_GT(plains, strand);
    EXPECT_GT(strand, 0u);
    // Ground cover alone must not bring trees back.
    for (const char* biome : {"desert", "badlands", "alpine", "tundra"})
        EXPECT_EQ(count(biome, 1.0f), 0u) << biome;
    // A biome from a mod or a later pack follows its ground cover.
    EXPECT_EQ(count("glass_waste", 0.05f), 0u);
    EXPECT_GT(count("fern_hollow", 0.5f), 0u);
    EXPECT_EQ(count("fern_hollow", 0.84f), woodland);
}

TEST(WorldScatter, TreesStopAtABiomeEdgeInsideACell) {
    auto params = SyntheticParams();
    params.biome_names = {"woodland", "desert"};
    auto queries = FlatQueries();
    queries.biome_id = [](float x, float) -> std::uint8_t {
        return x < 64.0f ? 0 : 1;
    };
    const auto edged = All(WorldScatter(params, queries), ScatterLayer::Tree);
    queries.biome_id = [](float, float) -> std::uint8_t {
        return 0;
    };
    const auto wooded = All(WorldScatter(params, queries), ScatterLayer::Tree);
    ExpectOnlyDropped(wooded, edged, [](const auto& p) { return p.position.x >= 64.0f; });
}

TEST(WorldScatter, PartWeightsChooseTheSpeciesByBiome) {
    auto params = SyntheticParams();
    params.biome_names = {"woodland", "wetland", "plains"};
    params.parts = {
        {ScatterLayer::Tree, {{"oak", 2}}, 8.0f, {{"woodland", 3.0f}, {"wetland", 1.0f}}},
        {ScatterLayer::Tree, {{"willow", 2}}, 8.0f, {{"woodland", 1.0f}}},
    };
    const auto counts = [&](std::uint8_t biome) {
        auto queries = FlatQueries();
        queries.biome_id = [biome](float, float) {
            return biome;
        };
        std::array<std::size_t, 2> out{};
        for (const auto& p : All(WorldScatter(params, queries), ScatterLayer::Tree))
            ++out.at(p.part);
        return out;
    };
    const auto woodland = counts(0);
    EXPECT_GT(woodland[1], 0u);
    EXPECT_NEAR(static_cast<double>(woodland[0]) / static_cast<double>(woodland[1]), 3.0, 0.5);
    const auto wetland = counts(1);
    EXPECT_GT(wetland[0], 0u);
    EXPECT_EQ(wetland[1], 0u);
    // Plains carry trees, but none of these species grows there.
    EXPECT_EQ(counts(2), (std::array<std::size_t, 2>{}));
}

TEST(WorldScatter, EveryCanopyIsATreePartAndMovesNoTree) {
    const std::vector<std::string> canopies{"gen_a", "gen_b", "gen_c"};
    const auto one = ScatterTreeParts({}, 8.0f);
    ASSERT_EQ(one.size(), 1u);
    ASSERT_EQ(one[0].meshes.size(), 3u);
    EXPECT_EQ(one[0].meshes[2].key, Luminumbra::Rendering::TreeMeshPrefix() + "leaves.lmesh");
    const auto three = ScatterTreeParts(canopies, 8.0f);
    ASSERT_EQ(three.size(), canopies.size());
    for (std::size_t i = 0; i < three.size(); ++i) {
        ASSERT_EQ(three[i].meshes.size(), 3u);
        const auto prefix = Luminumbra::Rendering::CanopyVariantPrefix(canopies[i]);
        EXPECT_EQ(three[i].meshes[0].key, prefix + "trunk.lmesh");
        EXPECT_EQ(three[i].meshes[1].key, prefix + "branches.lmesh");
        EXPECT_EQ(three[i].meshes[2].key, prefix + "leaves.lmesh");
    }

    auto params = SyntheticParams();
    params.biome_names = {"woodland", "plains"};
    auto queries = FlatQueries();
    queries.biome_id = [](float x, float) {
        return static_cast<std::uint8_t>(x < 0.0f ? 0 : 1);
    };
    const auto trees = [&](const std::vector<ScatterPart>& parts) {
        params.parts = parts;
        return All(WorldScatter(params, queries), ScatterLayer::Tree);
    };
    const auto single = trees(one);
    auto mixed = trees(three);
    std::array<std::size_t, 3> counts{};
    for (auto& placement : mixed) {
        ++counts.at(placement.part);
        placement.part = 0;
    }
    // Same trees, sizes and turns; only the species differs.
    EXPECT_EQ(Of(mixed), Of(single));
    for (const auto count : counts)
        EXPECT_NEAR(static_cast<double>(count) / static_cast<double>(mixed.size()), 1.0 / 3.0, 0.1);
}

TEST(WorldScatter, NothingStandsInWaterOrUnderACaveRoof) {
    const auto& biomes = ShippedBiomes().biomes();
    const auto woodland =
        std::ranges::find_if(biomes, [](const auto& b) { return b.name == "woodland"; });
    ASSERT_NE(woodland, biomes.end());
    const auto placed = [id = woodland->id](ScatterQueries queries) {
        queries.biome_id = [id](float, float) {
            return id;
        };
        std::array<std::size_t, kScatterLayerCount> out{};
        const WorldScatter scatter(SyntheticParams(), queries);
        for (std::size_t i = 0; i < out.size(); ++i)
            out[i] = All(scatter, static_cast<ScatterLayer>(i)).size();
        return out;
    };
    for (const auto n : placed(FlatQueries()))
        EXPECT_GT(n, 0u);
    auto drowned = FlatQueries();
    drowned.water_level = [](float, float) {
        return 10.0f;
    };
    EXPECT_EQ(placed(drowned), (std::array<std::size_t, kScatterLayerCount>{}));

    // The voxel ground may lie below the height estimate. That must count too.
    auto low = FlatQueries(10.9f);
    low.density_at = [](float, float y, float) {
        return y - 9.2f;
    };
    low.water_level = [](float, float) {
        return 9.5f;
    };
    EXPECT_EQ(placed(low), (std::array<std::size_t, kScatterLayerCount>{}));

    auto roofed = FlatQueries();
    roofed.density_at = [](float, float y, float) {
        return y > 14.5f ? -1.0f : y - 10.0f;
    };
    EXPECT_EQ(placed(roofed)[0], 0u);
}

TEST(WorldScatter, SlopeThinsTreesAndBushesAndGathersRocks) {
    const auto slope = [](float grade) {
        auto queries = SyntheticQueries();
        queries.terrain_height = [grade](float x, float) {
            return 2000.0f + grade * x;
        };
        queries.density_at = [grade](float x, float y, float) {
            return y - (2000.0f + grade * x);
        };
        const WorldScatter scatter(SyntheticParams(), queries);
        std::array<std::size_t, kScatterLayerCount> out{};
        for (const auto layer : kLayers)
            out.at(static_cast<std::size_t>(layer)) = All(scatter, layer).size();
        return out;
    };
    const auto flat = slope(0.0f), gentle = slope(0.2f), steep = slope(1.5f);
    EXPECT_GT(flat[0], 0u);
    EXPECT_EQ(steep[0], 0u);
    EXPECT_GT(gentle[1], flat[1]);
    EXPECT_GT(flat[2], gentle[2]);
    EXPECT_GT(gentle[2], 0u);
    EXPECT_EQ(steep[2], 0u);
}

TEST(WorldScatter, VoxelSupportPreservesSettlingAndRejectsAnOpenShaft) {
    auto queries = FlatQueries();
    // Only lattice nodes are authoritative. Off-grid density queries see air.
    queries.density_at = [](float x, float y, float z) {
        return x == std::floor(x) && z == std::floor(z) ? y - 9.25f : 1.0f;
    };
    const WorldScatter supported(SyntheticParams(), queries);
    const std::array settle{0.0f, 0.35f, 0.12f};
    for (const auto layer : kLayers) {
        const auto placements = All(supported, layer);
        ASSERT_FALSE(placements.empty());
        for (const auto& p : placements) {
            const float expected = settle.at(static_cast<std::size_t>(layer)) * p.scale.x;
            ASSERT_FLOAT_EQ(p.settle, expected);
            ASSERT_FLOAT_EQ(p.position.y + expected, 9.25f);
        }
    }
    queries.density_at = [](float, float, float) {
        return 1.0f;
    };
    const WorldScatter open(SyntheticParams(), queries);
    for (const auto layer : kLayers)
        EXPECT_TRUE(All(open, layer).empty());
}

TEST(WorldScatter, StructureColumnsStayClearAndMoveNothingElse) {
    const WorldScatter all(SyntheticParams(), SyntheticQueries());
    auto queries = SyntheticQueries();
    queries.structure_in_cell = [](int x, int) {
        return x < 100;
    };
    const WorldScatter filtered(SyntheticParams(), queries);
    for (const auto layer : kLayers) {
        ExpectOnlyDropped(All(all, layer), All(filtered, layer), [](const auto& p) {
            return p.position.x < 100.0f;
        });
    }
}

// The spawn search does not know about trees. Without the clearing a crown can
// fill the first view. Every other placement must stay where it was.
TEST(WorldScatter, NoTreeStandsInTheSpawnClearing) {
    std::size_t removed = 0;
    for (int i = 0; i < 16; ++i) {
        auto params = SyntheticParams();
        params.spawn_anchor.x = 8.0f + 16.0f * static_cast<float>(i);
        const WorldScatter cleared(params, SyntheticQueries());
        const glm::vec2 anchor = params.spawn_anchor;
        params.spawn_clear_radius_m = 0.0f;
        const WorldScatter all(params, SyntheticQueries());
        auto expected = All(all, ScatterLayer::Tree, 3);
        removed += std::erase_if(expected, [&](const auto& p) {
            const float dz = p.position.z - anchor.y;
            const float from_strip = dz - std::clamp(dz, 0.0f, 20.0f);
            return std::hypot(p.position.x - anchor.x, from_strip) < 16.0f;
        });
        EXPECT_EQ(Of(All(cleared, ScatterLayer::Tree, 3)), Of(expected));
        for (const auto layer : {ScatterLayer::Rock, ScatterLayer::Bush})
            EXPECT_EQ(Of(All(cleared, layer, 3)), Of(All(all, layer, 3)));
    }
    EXPECT_GT(removed, 0u);
}

// The release capture looks over the grove from behind spawn. A tree beside that
// camera hid the sky and failed the night checks of the first v0.3.3 candidate.
TEST(WorldScatter, NoTreeStandsBesideTheGroveCamera) {
    std::size_t near_camera_before = 0;
    for (int i = 0; i < 16; ++i) {
        auto params = SyntheticParams();
        params.spawn_anchor.x = 8.0f + 16.0f * static_cast<float>(i);
        const auto camera = Luminumbra::TimelapseVista::GroveFraming(
                                glm::vec3(params.spawn_anchor.x, 0.0f, params.spawn_anchor.y))
                                .position;
        const auto near_camera = [&](const auto& tree) {
            return std::hypot(tree.position.x - camera.x, tree.position.z - camera.z) < 16.0f;
        };
        const auto cleared = All(WorldScatter(params, SyntheticQueries()), ScatterLayer::Tree, 3);
        EXPECT_TRUE(std::ranges::none_of(cleared, near_camera));
        params.spawn_clear_overlook_m = 0.0f;
        const auto round = All(WorldScatter(params, SyntheticQueries()), ScatterLayer::Tree, 3);
        near_camera_before += static_cast<std::size_t>(std::ranges::count_if(round, near_camera));
    }
    EXPECT_GT(near_camera_before, 0u);
}

TEST(WorldScatter, LandmarkProtectionFiltersFinalScaleAndMovesNothingElse) {
    auto params = SyntheticParams();
    const WorldScatter original(params, SyntheticQueries());
    auto rules = std::make_shared<Luminumbra::Rendering::LandmarkVolumes>();
    rules->protect_radius({100, -40}, 300, 2);
    params.landmarks = rules;
    const WorldScatter guarded(params, SyntheticQueries());
    const std::array top{8.0f, 1.0f, 1.0f};
    const std::array settle{0.0f, 0.35f, 0.12f};
    for (const auto layer : kLayers) {
        const auto i = static_cast<std::size_t>(layer);
        ExpectOnlyDropped(All(original, layer), All(guarded, layer), [&](const auto& p) {
            return std::hypot(p.position.x - 100, p.position.z + 40) <= 300 &&
                   top.at(i) * p.scale.y - settle.at(i) * p.scale.x > 2;
        });
    }
}

TEST(WorldScatter, CellsInReachAreCompleteAndNearestFirst) {
    const glm::vec2 focus{-37.0f, 610.0f};
    const float reach = ScatterRule(ScatterLayer::Tree).reach_m;
    const auto cells = ScatterCellsInReach(ScatterLayer::Tree, focus, reach);
    const std::set<ScatterCell> unique(cells.begin(), cells.end());
    EXPECT_EQ(unique.size(), cells.size());
    EXPECT_TRUE(std::ranges::is_sorted(
        cells, {}, [&](const auto& cell) { return ScatterCellDistance(cell, focus); }));
    for (int z = -20; z < 20; ++z) {
        for (int x = -20; x < 20; ++x) {
            const ScatterCell cell{ScatterLayer::Tree, x, z};
            EXPECT_EQ(unique.contains(cell), ScatterCellDistance(cell, focus) <= reach);
        }
    }
}

// ---- Streaming -----------------------------------------------------------------

using Drawn = std::multiset<std::tuple<std::string, std::uint32_t, float, float, float, float>>;
Drawn Snapshot(const entt::registry& registry) {
    Drawn out;
    for (const auto [entity, transform, mesh] :
         registry.view<const C::TransformComponent, const C::StaticMeshComponent>().each())
        out.emplace(mesh.meshPath,
                    mesh.materialId,
                    transform.position.x,
                    transform.position.y,
                    transform.position.z,
                    transform.scale.x);
    return out;
}

class WorldScatterStreaming : public ::testing::Test {
protected:
    void SetUp() override {
        jobs.startup(2);
        scatter = std::make_shared<const WorldScatter>(SyntheticParams(), SyntheticQueries());
    }
    void TearDown() override {
        jobs.shutdown();
    }
    // Streams at one position until nothing is left to do.
    static bool Settle(WorldScatterStreamer& streamer, glm::vec2 focus) {
        for (int frame = 0; frame < 20000; ++frame) {
            streamer.update(focus, false);
            const auto stats = streamer.stats();
            if (stats.pending_cells == 0 && stats.jobs == 0)
                return true;
            streamer.wait_for_jobs();
        }
        return false;
    }

    Luminumbra::JobSystem jobs;
    std::shared_ptr<const WorldScatter> scatter;
};

// Takes every third rock, like a kit that replaces a share of them, and keeps the live ones.
struct RockTaker {
    using Point = std::array<std::uint32_t, 3>;
    std::set<Point> live;
    std::size_t unknown_removals = 0;

    static Point Bits(const glm::vec3& p) {
        return {std::bit_cast<std::uint32_t>(p.x),
                std::bit_cast<std::uint32_t>(p.y),
                std::bit_cast<std::uint32_t>(p.z)};
    }
    static bool Takes(const glm::vec3& p) {
        return std::bit_cast<std::uint32_t>(p.x) % 3 == 0;
    }
    ScatterRockStandIns hooks() {
        return {.place =
                    [this](const glm::vec3& p) {
                        if (!Takes(p))
                            return false;
                        live.insert(Bits(p));
                        return true;
                    },
                .remove =
                    [this](const glm::vec3& p) {
                        unknown_removals += 1 - live.erase(Bits(p));
                    }};
    }
};

TEST_F(WorldScatterStreaming, TakenRocksAreDrawnOnceAndGivenBackAtTheSamePoint) {
    // What must stand around a focus: the taken ground points, and the meshes of the rest.
    const auto expect = [&](const WorldScatter& content, glm::vec2 focus) {
        std::pair<std::set<RockTaker::Point>, Drawn> out;
        for (const auto layer : kLayers) {
            for (const auto& cell : ScatterCellsInReach(layer, focus, ScatterRule(layer).reach_m)) {
                for (const auto& p : content.cell(cell)) {
                    const auto& ground = p.surface;
                    if (layer == ScatterLayer::Rock && RockTaker::Takes(ground)) {
                        out.first.insert(RockTaker::Bits(ground));
                        continue;
                    }
                    for (const auto& mesh : content.parts()[p.part].meshes)
                        out.second.emplace(mesh.key,
                                           mesh.material,
                                           p.position.x,
                                           p.position.y,
                                           p.position.z,
                                           p.scale.x);
                }
            }
        }
        return out;
    };
    for (const bool complete : {true, false}) {
        SCOPED_TRACE(complete);
        entt::registry registry;
        RockTaker taker;
        WorldScatterStreamer streamer(jobs, registry, scatter, taker.hooks());
        const auto go = [&](glm::vec2 focus) {
            if (complete)
                streamer.update(focus, true);
            else
                ASSERT_TRUE(Settle(streamer, focus));
        };
        const glm::vec2 home{310.0f, -95.0f};
        // Far enough that no cell stays; the way back asks for the same rocks again.
        for (const auto focus : {home, home + glm::vec2(5000, 0), home}) {
            ASSERT_NO_FATAL_FAILURE(go(focus));
            const auto [taken, drawn] = expect(*scatter, focus);
            ASSERT_FALSE(taken.empty());
            EXPECT_EQ(taker.live, taken);
            EXPECT_EQ(Snapshot(registry), drawn);
            EXPECT_EQ(taker.unknown_removals, 0u);
        }
        // New terrain gives every taken rock back before anything loads again.
        const auto next = std::make_shared<const WorldScatter>(SyntheticParams(), FlatQueries());
        streamer.replace(next);
        EXPECT_TRUE(taker.live.empty());
        EXPECT_EQ(taker.unknown_removals, 0u);
        ASSERT_NO_FATAL_FAILURE(go(home));
        EXPECT_EQ(taker.live, expect(*next, home).first);
    }
}

TEST_F(WorldScatterStreaming, CompleteFillsTheFirstFrameAndMatchesTheCells) {
    entt::registry registry;
    WorldScatterStreamer streamer(jobs, registry, scatter);
    EXPECT_TRUE(Snapshot(registry).empty());
    const glm::vec2 focus{310.0f, -95.0f};
    streamer.update(focus, true);
    const auto stats = streamer.stats();
    EXPECT_EQ(stats.pending_cells, 0u);
    EXPECT_EQ(stats.jobs, 0u);

    Drawn expected;
    for (const auto layer : kLayers) {
        for (const auto& cell : ScatterCellsInReach(layer, focus, ScatterRule(layer).reach_m)) {
            for (const auto& p : scatter->cell(cell)) {
                for (const auto& mesh : scatter->parts()[p.part].meshes)
                    expected.emplace(mesh.key,
                                     mesh.material,
                                     p.position.x,
                                     p.position.y,
                                     p.position.z,
                                     p.scale.x);
            }
        }
    }
    EXPECT_GT(expected.size(), 10000u);
    EXPECT_EQ(Snapshot(registry), expected);
    EXPECT_EQ(stats.live_entities, expected.size());
    RecordProperty("trees", static_cast<int>(stats.placements[0]));
    RecordProperty("rocks", static_cast<int>(stats.placements[1]));
    RecordProperty("bushes", static_cast<int>(stats.placements[2]));
}

TEST_F(WorldScatterStreaming, AnyRouteGivesTheSamePlacements) {
    const glm::vec2 goal{900.0f, 700.0f};
    const auto arrive = [&](const std::vector<glm::vec2>& route) {
        entt::registry registry;
        WorldScatterStreamer streamer(jobs, registry, scatter);
        for (const auto stop : route) {
            streamer.update(stop, false); // leave before the area has loaded
            EXPECT_TRUE(Settle(streamer, stop));
        }
        streamer.update(goal, true);
        // Cells in the unload margin depend on the route. Compare what is in reach.
        Drawn near;
        for (const auto& entry : Snapshot(registry)) {
            if (std::hypot(std::get<2>(entry) - goal.x, std::get<4>(entry) - goal.y) <=
                ScatterRule(ScatterLayer::Bush).reach_m)
                near.insert(entry);
        }
        return near;
    };
    const auto direct = arrive({});
    EXPECT_FALSE(direct.empty());
    EXPECT_EQ(arrive({{0, 0}, {900, 0}}), direct);
    EXPECT_EQ(arrive({{-2000, 3000}, {900, 690}, {0, 700}}), direct);
}

TEST_F(WorldScatterStreaming, StreamedAndCompleteFillsAgree) {
    entt::registry streamed_registry, complete_registry;
    WorldScatterStreamer streamed(jobs, streamed_registry, scatter);
    WorldScatterStreamer complete(jobs, complete_registry, scatter);
    ASSERT_TRUE(Settle(streamed, {40, 40}));
    complete.update({40, 40}, true);
    EXPECT_EQ(Snapshot(streamed_registry), Snapshot(complete_registry));
}

TEST_F(WorldScatterStreaming, NoFrameExceedsTheEntityBudget) {
    entt::registry registry;
    WorldScatterStreamer streamer(jobs, registry, scatter);
    std::size_t changes = 0;
    const auto count = [&](entt::registry&, entt::entity) {
        ++changes;
    };
    registry.on_construct<C::StaticMeshComponent>().connect<&decltype(count)::operator()>(count);
    registry.on_destroy<C::StaticMeshComponent>().connect<&decltype(count)::operator()>(count);

    // A new area: the larger budget.
    for (int frame = 0; frame < 20000; ++frame) {
        changes = 0;
        streamer.update({0, 0}, false);
        ASSERT_LE(changes, WorldScatterStreamer::kBacklogEntityBudget);
        if (streamer.stats().pending_cells == 0)
            break;
        streamer.wait_for_jobs();
    }
    ASSERT_EQ(streamer.stats().pending_cells, 0u);
    // A run at 12 m/s and 60 frames per second: always the small one, and it keeps up.
    std::size_t moved = 0, worst_backlog = 0;
    for (int frame = 0; frame < 6000; ++frame) {
        changes = 0;
        streamer.update({0.2f * static_cast<float>(frame), 0}, false);
        streamer.wait_for_jobs();
        ASSERT_LE(changes, WorldScatterStreamer::kEntityBudget);
        moved += changes;
        worst_backlog = std::max(worst_backlog, streamer.stats().pending_cells);
    }
    EXPECT_GT(moved, 10000u);
    EXPECT_LE(worst_backlog, WorldScatterStreamer::kBacklogCells);
}

TEST_F(WorldScatterStreaming, WalkingOverACellEdgeDoesNoWork) {
    entt::registry registry;
    WorldScatterStreamer streamer(jobs, registry, scatter);
    // Visit both sides once. After that every needed cell is resident.
    streamer.update({-10, 0}, true);
    streamer.update({10, 0}, true);
    std::size_t changes = 0;
    const auto count = [&](entt::registry&, entt::entity) {
        ++changes;
    };
    registry.on_construct<C::StaticMeshComponent>().connect<&decltype(count)::operator()>(count);
    registry.on_destroy<C::StaticMeshComponent>().connect<&decltype(count)::operator()>(count);
    for (int i = 0; i < 40; ++i) {
        streamer.update({i % 2 ? 10 : -10, 0}, false);
        EXPECT_EQ(streamer.stats().jobs, 0u);
    }
    EXPECT_EQ(changes, 0u);
}

TEST_F(WorldScatterStreaming, TravelNeitherLeaksNorRunsOutOfEntities) {
    entt::registry registry;
    const auto before = registry.create();
    WorldScatterStreamer streamer(jobs, registry, scatter);
    const auto after = registry.create();
    const auto created = registry.storage<entt::entity>().size();
    const auto pool = streamer.stats().pool_entities;
    EXPECT_EQ(created, pool + 2);
    for (int step = 0; step < 60; ++step) {
        const float t = static_cast<float>(step);
        // Unaligned steps, so the discs meet the grid at many offsets.
        const glm::vec2 focus{t * 211.3f, std::sin(t) * 1700.0f};
        streamer.update(focus, step % 3 != 0);
        streamer.update(focus, true);
        const auto stats = streamer.stats();
        ASSERT_EQ(stats.pending_cells, 0u) << "the pool ran dry";
        ASSERT_EQ(registry.view<C::StaticMeshComponent>().size(), stats.live_entities);
        ASSERT_EQ(registry.storage<C::TransformComponent>().size(), stats.live_entities);
        ASSERT_EQ(stats.pool_entities, pool);
    }
    // Streaming must not touch the ids that the simulation gets.
    EXPECT_EQ(registry.storage<entt::entity>().size(), created);
    EXPECT_TRUE(registry.valid(before));
    EXPECT_TRUE(registry.valid(after));
    EXPECT_EQ(entt::to_integral(registry.create()), entt::to_integral(after) + 1);
}

// The pool is sized from cell limits, so check the worst case and not just the
// cells of one landscape: each resident cell full.
TEST_F(WorldScatterStreaming, PoolCoversEveryResidentCellAtItsLimit) {
    entt::registry registry;
    const WorldScatterStreamer streamer(jobs, registry, scatter);
    std::size_t worst = 0;
    for (int i = 0; i < 1024; ++i) {
        const glm::vec2 focus{static_cast<float>(i % 32) * 4.0f, static_cast<float>(i / 32) * 4.0f};
        std::size_t need = 0;
        for (const auto layer : kLayers) {
            const auto& rule = ScatterRule(layer);
            need += ScatterCellsInReach(
                        layer, focus, rule.reach_m + WorldScatterStreamer::kUnloadMargin)
                        .size() *
                    static_cast<std::size_t>(rule.max_per_cell) *
                    scatter->meshes_per_placement(layer);
        }
        worst = std::max(worst, need);
    }
    EXPECT_LE(worst, streamer.stats().pool_entities);
    // The caps of the old one-shot dressing: 28,000 trees of three meshes, 14,000
    // rocks and 40,000 bushes.
    EXPECT_LE(streamer.stats().pool_entities, 28000u * 3 + 14000u + 40000u);
    RecordProperty("worst_case_entities", static_cast<int>(worst));
    RecordProperty("pool_entities", static_cast<int>(streamer.stats().pool_entities));
}

TEST_F(WorldScatterStreaming, ReplaceDropsTheOldWorldAndLoadsTheNewOne) {
    entt::registry registry;
    WorldScatterStreamer streamer(jobs, registry, scatter);
    streamer.update({0, 0}, true);
    streamer.update({500, 0}, false); // leave jobs in flight
    auto params = SyntheticParams();
    params.seed = 99;
    const auto next = std::make_shared<const WorldScatter>(params, SyntheticQueries());
    streamer.replace(next);
    EXPECT_EQ(streamer.stats().live_entities, 0u);
    EXPECT_TRUE(Snapshot(registry).empty());
    streamer.update({0, 0}, true);

    entt::registry fresh_registry;
    WorldScatterStreamer fresh(jobs, fresh_registry, next);
    fresh.update({0, 0}, true);
    EXPECT_EQ(Snapshot(registry), Snapshot(fresh_registry));
}

// World reads need the generator lock for the whole cell.
TEST_F(WorldScatterStreaming, EveryWorldReadHoldsTheReadScope) {
    struct Probe {
        std::atomic<int> scopes{0};
        std::atomic<int> unguarded{0};
    };
    const auto probe = std::make_shared<Probe>();
    thread_local int depth = 0;
    auto queries = SyntheticQueries();
    queries.read_scope = [probe]() -> std::shared_ptr<void> {
        ++probe->scopes;
        ++depth;
        return {nullptr, [](void*) {
                    --depth;
                }};
    };
    queries.terrain_height = [probe](float x, float z) {
        probe->unguarded += depth == 1 ? 0 : 1;
        return RollingHeight(x, z);
    };
    entt::registry registry;
    WorldScatterStreamer streamer(
        jobs, registry, std::make_shared<const WorldScatter>(SyntheticParams(), queries));
    streamer.update({0, 0}, true);
    EXPECT_EQ(static_cast<std::size_t>(probe->scopes), streamer.stats().resident_cells);
    EXPECT_EQ(probe->unguarded, 0);
}

TEST_F(WorldScatterStreaming, DestructionWaitsForJobsInFlight) {
    entt::registry registry;
    std::atomic<int> running{0};
    auto queries = SyntheticQueries();
    queries.terrain_height = [&](float x, float z) {
        ++running;
        const float h = RollingHeight(x, z);
        --running;
        return h;
    };
    {
        WorldScatterStreamer streamer(
            jobs, registry, std::make_shared<const WorldScatter>(SyntheticParams(), queries));
        streamer.update({0, 0}, false);
        streamer.update({9000, 0}, false); // abandons the first jobs
    }
    EXPECT_EQ(running, 0);
}

// ---- Kit rocks: what this client draws is what every peer collides with --------

using Luminumbra::Systems::SHIELD_WorldSystem;
namespace World = Luminumbra::World;

World::RockShapes KitRocks() {
    std::vector<luminumbra::body::RockShape> shapes(2);
    for (auto& shape : shapes) {
        shape.solids.push_back({.center = {0, 1, 0}, .half_extents = {1, 1, 1}, .points = {}});
        shape.height = 2;
    }
    return std::make_shared<const std::vector<luminumbra::body::RockShape>>(std::move(shapes));
}

std::unique_ptr<SHIELD_WorldSystem> HillWorld(int seed) {
    return std::make_unique<SHIELD_WorldSystem>(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), seed);
}

using RockKey = std::tuple<std::uint64_t, std::uint32_t, float>; // identity, shape, height
constexpr int kRockCells = 2;                                    // each side of the origin

std::set<RockKey> DrawnRocks(const SHIELD_WorldSystem& world, const World::RockShapes& shapes) {
    auto params = SyntheticParams();
    params.seed = static_cast<std::uint64_t>(world.get_seed());
    params.biome_names = World::ScatterBiomeNames(world);
    params.solid_rocks = shapes;
    params.rock_rules = World::WorldRockRules(world, shapes);
    std::set<RockKey> out;
    for (const auto& rock : All(WorldScatter(params, World::ScatterWorldQueries(world)),
                                ScatterLayer::Rock,
                                kRockCells)) {
        if (const auto kit = World::ChooseRock(rock.surface, *shapes))
            out.emplace(kit->id, kit->shape, static_cast<float>(rock.surface.y - kit->sink));
    }
    return out;
}

std::set<RockKey>
SolidRocks(const SHIELD_WorldSystem& world, const World::RockShapes& shapes, bool backwards) {
    const auto field = World::WorldRockFields(shapes)(world);
    constexpr int kSpan = kRockCells * static_cast<int>(kScatterCellSize) / 16;
    std::vector<std::pair<int, int>> columns;
    for (int z = -kSpan; z < kSpan; ++z)
        for (int x = -kSpan; x < kSpan; ++x)
            columns.emplace_back(x, z);
    if (backwards)
        std::ranges::reverse(columns);
    std::set<RockKey> out;
    for (const auto& [x, z] : columns) {
        if (const auto rocks = field->column(x, z)) {
            for (const auto& pose : rocks->poses)
                out.emplace(pose.id, pose.shape, pose.origin.y);
        }
    }
    return out;
}

TEST(WorldScatterKitRocks, DrawnAndSolidRocksAgreeForEverySeedAndRegionOrder) {
    const auto shapes = KitRocks();
    std::set<std::set<RockKey>> layouts;
    for (const int seed : {1337, 7, 90210}) {
        SCOPED_TRACE(seed);
        // Each peer has its own world object.
        const auto client = HillWorld(seed), server = HillWorld(seed);
        const auto drawn = DrawnRocks(*client, shapes);
        EXPECT_FALSE(drawn.empty());
        EXPECT_EQ(SolidRocks(*client, shapes, false), drawn);
        EXPECT_EQ(SolidRocks(*server, shapes, true), drawn);
        layouts.insert(drawn);
    }
    EXPECT_EQ(layouts.size(), 3u);
}

TEST(WorldScatterKitRocks, OnlyAKitClearsRocksFromTheSpawn) {
    const auto world = HillWorld(1337);
    EXPECT_EQ(World::WorldRockRules(*world, nullptr).clear_radius_m, 0.0f);
    EXPECT_FALSE(World::WorldRockFields(nullptr));

    // A slope full of rocks, so the spawn area would not be empty by chance.
    auto queries = SyntheticQueries();
    queries.terrain_height = [](float x, float) {
        return 500.0f + x;
    };
    queries.density_at = [](float x, float y, float) {
        return y - 500.0f - x;
    };
    const auto rules = World::WorldRockRules(*world, KitRocks());
    ASSERT_GT(rules.clear_radius_m, 0.0f);
    const auto near_spawn = [&](const World::RockSiteRules& used) {
        std::size_t count = 0;
        const auto cell = [](float at) {
            return static_cast<int>(std::floor(at / kScatterCellSize));
        };
        for (int z = -1; z <= 1; ++z) {
            for (int x = -1; x <= 1; ++x) {
                for (const auto& rock : World::RockSites(1337,
                                                         {},
                                                         used,
                                                         queries,
                                                         cell(rules.clear_center.x) + x,
                                                         cell(rules.clear_center.y) + z)) {
                    const glm::vec2 at{rock.surface.x, rock.surface.z};
                    count += glm::distance(at, rules.clear_center) < rules.clear_radius_m;
                }
            }
        }
        return count;
    };
    EXPECT_GT(near_spawn({}), 0u);
    EXPECT_EQ(near_spawn(rules), 0u);
}

// A tree is tended where it is drawn.
TEST(WorldScatterTest, TheTreesOfTheSimulationAreTheOnesDrawn) {
    const auto params = SyntheticParams();
    const auto queries = SyntheticQueries();
    const WorldScatter scatter(params, queries);
    const Luminumbra::World::PlantSiteRules rules{.spawn = params.spawn_anchor};
    std::size_t trees = 0;
    for (const auto& cell : Block(ScatterLayer::Tree, 1)) {
        for (const auto& drawn : scatter.cell(cell)) {
            ++trees;
            const auto found = Luminumbra::World::NearestWildTree(
                params.seed, params.biome_names, rules, queries, drawn.position, 0.5f);
            if (!found)
                FAIL() << "no wild tree at a drawn one";
            EXPECT_EQ(found->position, drawn.position);
        }
    }
    EXPECT_GT(trees, 0u);
    EXPECT_FALSE(
        Luminumbra::World::NearestWildTree(params.seed,
                                           params.biome_names,
                                           rules,
                                           queries,
                                           {params.spawn_anchor.x, 0, params.spawn_anchor.y},
                                           3.0f));
}

TEST(WorldScatterTest, ATreeHiddenByALandmarkCannotBeTended) {
    auto params = SyntheticParams();
    params.spawn_clear_radius_m = 0.0f;
    const auto queries = SyntheticQueries();
    const auto before = All(WorldScatter(params, queries), ScatterLayer::Tree, 1);
    auto landmarks = std::make_shared<World::LandmarkVolumes>();
    landmarks->protect_radius({30, 30}, 40, 2);
    landmarks->frame({{-120, -60}, {0, -60}, 0.5f});
    params.landmarks = landmarks;
    const auto drawn = Of(All(WorldScatter(params, queries), ScatterLayer::Tree, 1));
    // Peers may have other meshes. That must not change which trees stand.
    for (auto& part : params.parts)
        part.top_m = 0.1f;
    EXPECT_EQ(Of(All(WorldScatter(params, queries), ScatterLayer::Tree, 1)), drawn);

    const World::PlantSiteRules rules{
        .spawn = params.spawn_anchor, .clear_radius_m = 0.0f, .landmarks = landmarks};
    std::size_t hidden = 0, kept = 0;
    for (const auto& tree : before) {
        const bool visible = std::ranges::find(drawn, Of(tree)) != drawn.end();
        const auto found = World::NearestWildTree(
            params.seed, params.biome_names, rules, queries, tree.position, 0.01f);
        EXPECT_EQ(found.has_value(), visible) << tree.position.x << ',' << tree.position.z;
        ++(visible ? kept : hidden);
    }
    EXPECT_GT(hidden, 0u);
    EXPECT_GT(kept, 0u);
}

// The world's own rules reach both sides.
TEST(WorldScatterTest, DrawingAndTendingTakeTheirRulesFromTheWorld) {
    const auto world = HillWorld(1337);
    const auto count = [&] {
        auto params = ScatterWorldParams(*world);
        params.parts = SyntheticParams().parts;
        const auto rules = World::WorldPlantRules(*world);
        EXPECT_EQ(params.spawn_anchor, rules.spawn);
        EXPECT_EQ(params.landmarks, rules.landmarks);
        const auto drawn =
            All(WorldScatter(params, World::ScatterWorldQueries(*world)), ScatterLayer::Tree, 1);
        for (const auto& tree : drawn)
            EXPECT_TRUE(luminumbra::foliage::WildTreeInReach(
                *world, luminumbra::foliage::WildTreeClearing(*world), tree.position));
        return drawn;
    };
    const auto open = count();
    ASSERT_FALSE(open.empty());
    auto landmarks = std::make_shared<World::LandmarkVolumes>();
    landmarks->protect_radius({0, 0}, 1000, 0);
    world->set_landmarks(landmarks);
    EXPECT_TRUE(count().empty());
    for (const auto& tree : open)
        EXPECT_FALSE(luminumbra::foliage::WildTreeInReach(
            *world, luminumbra::foliage::WildTreeClearing(*world), tree.position));
}

} // namespace
