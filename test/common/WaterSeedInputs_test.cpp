#include "../fixtures/TerrainFixtureParams.h"
#include "../support/GameSessionTestWorld.h"
#include "../support/IndexedSaveFixture.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/WaterAttribution.h"
#include "luminumbra_common/core/WaterComponents.h"
#include "luminumbra_common/core/WaterSeedColumnCache.h"
#include "luminumbra_common/core/WaterSeedInputs.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/RegionalWater.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "luminumbra_common/world/WaterfallSites.h"
#include "luminumbra_common/world/WorldStreamingState.h"
#include <entt/entity/registry.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using Systems::SHIELD_WorldSystem;
using Systems::WaterSystem;

Systems::TerrainGenParams SeedParams() {
    auto params = Test::SyntheticTerrainParams();
    params.lakes_enabled = true;
    params.height_offset = -12.0f;
    return params;
}

// A fixed resident fixture: no streaming, clock, rendering or filesystem work.
class SeedFixture {
private:
    SHIELD_WorldSystem m_world{nullptr, nullptr, SeedParams(), 777};
    WaterSystem m_water{nullptr, &m_world};
    entt::basic_registry<> m_registry;
    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> m_chunks;

public:
    explicit SeedFixture(int count = 1, JobSystem* jobs = nullptr)
        : m_water(jobs, &m_world) {
        for (int i = 0; i < count; ++i) {
            auto chunk = std::make_shared<Chunk>(IVec3(i - 4, 0, -2));
            EXPECT_TRUE(m_world.adopt_streamed_chunk(chunk));
            m_chunks.emplace(chunk->get_id(), std::move(chunk));
        }
    }

    SHIELD_WorldSystem& world() {
        return m_world;
    }
    const SHIELD_WorldSystem& world() const {
        return m_world;
    }
    WaterSystem& water() {
        return m_water;
    }
    const auto& chunks() const {
        return m_chunks;
    }

    void prepare(Chunk& chunk, bool ready = true) {
        auto inputs = std::make_shared<HighWaterSeedInputs>();
        inputs->generation = {m_world.water_seed_terrain_generation(),
                              chunk.water_seed_edit_generation()};
        if (ready) {
            const auto scope = m_world.acquire_worldgen_sample_scope();
            ComputeHighWaterSeedInputs(*inputs, chunk.get_coords(), m_world);
        } else {
            // Unpublished storage must never be consumed, even if it contains data.
            inputs->terrain.fill(10000.0f);
            inputs->rest.fill(-10000.0f);
        }
        chunk.stage_water_seed_inputs(std::move(inputs));
    }

    void tick(bool deterministic_authority = false) {
        m_water.update(m_registry, m_chunks, deterministic_authority);
    }
};

void ExpectSameWater(const SeedFixture& a, const SeedFixture& b) {
    EXPECT_EQ(a.world().debug_water_state_hash().hash, b.world().debug_water_state_hash().hash);
    EXPECT_EQ(a.world().debug_water_state_hash().water_chunks,
              b.world().debug_water_state_hash().water_chunks);
    for (const auto& [id, chunk] : a.chunks()) {
        const auto& other = *b.chunks().at(id);
        EXPECT_EQ(chunk->has_water_sim.load(), other.has_water_sim.load());
        EXPECT_EQ(chunk->water_bed_mm, other.water_bed_mm);
        EXPECT_EQ(chunk->water_depth_mm, other.water_depth_mm);
        EXPECT_EQ(chunk->water_edge_flux, other.water_edge_flux);
        ASSERT_EQ(chunk->water_rest_level.size(), other.water_rest_level.size());
        ASSERT_EQ(chunk->water_sim_terrain_height.size(), other.water_sim_terrain_height.size());
        for (std::size_t i = 0; i < chunk->water_rest_level.size(); ++i) {
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk->water_rest_level[i]),
                      std::bit_cast<std::uint32_t>(other.water_rest_level[i]));
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk->water_sim_terrain_height[i]),
                      std::bit_cast<std::uint32_t>(other.water_sim_terrain_height[i]));
        }
    }
}

void ExpectInlineSeed(SeedFixture& fixture, int resolution) {
    ASSERT_EQ(fixture.chunks().size(), 1u);
    const auto& chunk = *fixture.chunks().begin()->second;
    ASSERT_EQ(chunk.current_water_resolution.load(), resolution);
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    ASSERT_EQ(chunk.water_bed_mm.size(), cells);
    ASSERT_EQ(chunk.water_rest_level.size(), cells);
    ASSERT_EQ(chunk.water_sim_terrain_height.size(), cells);
    ASSERT_EQ(chunk.water_level_data.size(), cells);
    ASSERT_EQ(chunk.water_flow_data.size(), cells);
    EXPECT_EQ(fixture.water().cells_stepped_last_update(), 0u);
    std::vector<std::int32_t> beds;
    std::vector<std::int32_t> depths;
    const auto coords = chunk.get_coords();
    for (int z = 0; z < resolution; ++z) {
        for (int x = 0; x < resolution; ++x) {
            const float wx =
                static_cast<float>(coords.x * CHUNK_SIZE_X) +
                (static_cast<float>(x) + 0.5f) * (CHUNK_SIZE_X / static_cast<float>(resolution));
            const float wz =
                static_cast<float>(coords.z * CHUNK_SIZE_Z) +
                (static_cast<float>(z) + 0.5f) * (CHUNK_SIZE_Z / static_cast<float>(resolution));
            const float rest = fixture.world().WaterLevelAt(wx, wz);
            const float terrain = fixture.world().GetTerrainHeightAt(wx, wz);
            const auto cell = static_cast<std::size_t>(z) * static_cast<std::size_t>(resolution) +
                              static_cast<std::size_t>(x);
            beds.push_back(static_cast<std::int32_t>(std::lround(terrain * 1000)));
            const long depth = std::lround(static_cast<double>(rest - terrain) * 1000);
            depths.push_back(static_cast<std::int32_t>(depth > 0 ? depth : 0));
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk.water_rest_level[cell]),
                      std::bit_cast<std::uint32_t>(rest));
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk.water_level_data[cell]),
                      std::bit_cast<std::uint32_t>(rest));
            EXPECT_FLOAT_EQ(chunk.water_flow_data[cell].x, 0.0f);
            EXPECT_FLOAT_EQ(chunk.water_flow_data[cell].y, 0.0f);
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk.water_sim_terrain_height[cell]),
                      std::bit_cast<std::uint32_t>(terrain));
        }
    }
    EXPECT_EQ(chunk.water_bed_mm, beds);
    EXPECT_EQ(chunk.water_depth_mm, depths);
    std::uint64_t expected_hash = Luminumbra::Core::kFnv1a64HistoricalBasis;
    const auto mix = [&expected_hash](std::uint64_t value) {
        expected_hash ^= value;
        expected_hash *= 1099511628211ull;
    };
    mix(static_cast<std::uint64_t>(chunk.get_id()));
    for (const auto depth : depths)
        mix(static_cast<std::uint32_t>(depth));
    for (const auto bed : beds)
        mix(static_cast<std::uint32_t>(bed));
    EXPECT_EQ(fixture.world().debug_water_state_hash().hash, expected_hash);
}

TEST(WaterSeedInputs, HighCellsMatchOriginalInlineBitsIncludingEditedTerrain) {
    SeedFixture fixture;
    auto& chunk = *fixture.chunks().begin()->second;
    // Match saved/edited terrain provenance. High's historical inline sampler
    // remains analytic even when the voxel/heightmap payload has been edited.
    fixture.world().GenerateChunkData(chunk, 1);
    ASSERT_FALSE(chunk.heightmap_data.empty());
    ASSERT_FALSE(chunk.sdf_data.empty());
    for (int edit = 0; edit < 2; ++edit) {
        if (edit != 0) {
            constexpr std::size_t center = 8 + 8 * 17 + 8 * 17 * 17;
            const bool fill = chunk.sdf_data[center] >= 0;
            const auto coords = chunk.get_coords();
            const Vec3 center_pos(static_cast<float>(coords.x * CHUNK_SIZE_X + 8),
                                  8.0f,
                                  static_cast<float>(coords.z * CHUNK_SIZE_Z + 8));
            ASSERT_EQ(fixture.world().EditTerrainVoxel(center_pos, 2.0f, fill, nullptr), 1);
        }
        fixture.prepare(chunk);
        const auto& inputs = *chunk.water_seed_inputs();
        ASSERT_TRUE(inputs.ready.load(std::memory_order_acquire));
        EXPECT_EQ(inputs.generation.edit, chunk.water_seed_edit_generation());
        const auto coords = chunk.get_coords();
        // Independent oracle: the pre-change inline arithmetic, in cell order.
        for (int z = 0; z < 16; ++z) {
            for (int x = 0; x < 16; ++x) {
                const float wx = static_cast<float>(coords.x * CHUNK_SIZE_X) +
                                 (static_cast<float>(x) + 0.5f) * (CHUNK_SIZE_X / 16.0f);
                const float wz = static_cast<float>(coords.z * CHUNK_SIZE_Z) +
                                 (static_cast<float>(z) + 0.5f) * (CHUNK_SIZE_Z / 16.0f);
                const auto cell = static_cast<std::size_t>(z) * 16 + static_cast<std::size_t>(x);
                EXPECT_EQ(std::bit_cast<std::uint32_t>(inputs.rest[cell]),
                          std::bit_cast<std::uint32_t>(fixture.world().WaterLevelAt(wx, wz)));
                EXPECT_EQ(std::bit_cast<std::uint32_t>(inputs.terrain[cell]),
                          std::bit_cast<std::uint32_t>(fixture.world().GetTerrainHeightAt(wx, wz)));
            }
        }
    }
}

// The column cache must never change a value: every column, asked for in any vertical order,
// equals what the uncached template computes, bit for bit.
void ExpectColumnsMatchUncached(SHIELD_WorldSystem& world,
                                const std::vector<IVec3>& columns,
                                const std::string& label) {
    const auto scope = world.acquire_worldgen_sample_scope();
    for (const IVec3& column : columns) {
        HighWaterSeedInputs expected;
        ComputeHighWaterSeedInputs(expected, IVec3(column.x, 0, column.z), world);
        for (const int y : {3, -2, 0, 1, -1, 3, 0}) {
            HighWaterSeedInputs got;
            world.ComputeHighWaterSeedColumn(got,
                                             IVec3(column.x, y, column.z),
                                             SHIELD_WorldSystem::WaterSeedSite::GenerationJob);
            ASSERT_TRUE(got.ready.load(std::memory_order_acquire)) << label;
            EXPECT_EQ(got.resolution, HighWaterSeedInputs::kResolution) << label;
            for (std::size_t cell = 0; cell < HighWaterSeedInputs::kCells; ++cell) {
                ASSERT_EQ(std::bit_cast<std::uint32_t>(got.terrain[cell]),
                          std::bit_cast<std::uint32_t>(expected.terrain[cell]))
                    << label << " column " << column.x << "," << column.z << " y " << y << " cell "
                    << cell;
                ASSERT_EQ(std::bit_cast<std::uint32_t>(got.rest[cell]),
                          std::bit_cast<std::uint32_t>(expected.rest[cell]))
                    << label << " column " << column.x << "," << column.z << " y " << y << " cell "
                    << cell;
            }
        }
    }
}

TEST(WaterSeedColumnCache, EveryPresetAndSeedMatchesTheUncachedInputsBitForBit) {
    const std::vector<IVec3> columns{{0, 0, 0}, {-1, 0, -1}, {-7, 0, 3}, {5, 0, -9}, {-33, 0, -40}};
    const std::filesystem::path presets =
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets";
    int checked = 0;
    for (const auto& entry : std::filesystem::directory_iterator(presets)) {
        if (entry.path().extension() != ".json")
            continue;
        const auto preset = world::LoadTerrainPreset(entry.path());
        ASSERT_TRUE(preset.ok) << entry.path();
        auto params = preset.params;
        params.lakes_enabled = true;
        for (const int seed : {1337, -91, 424242}) {
            SHIELD_WorldSystem world(nullptr, nullptr, params, seed);
            ExpectColumnsMatchUncached(
                world, columns, entry.path().filename().string() + " seed " + std::to_string(seed));
            ++checked;
        }
    }
    EXPECT_GE(checked, 27);
}

TEST(WaterSeedColumnCache, ChangedSeedOrParametersNeverServeTheOldGeneration) {
    auto params = SeedParams();
    SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    const std::vector<IVec3> columns{{0, 0, 0}, {-3, 0, 2}};
    ExpectColumnsMatchUncached(world, columns, "seed 777");
    const auto before = world.water_seed_terrain_generation();
    EXPECT_GT(world.water_seed_cache_resident_bytes(), 0u);
    HighWaterSeedInputs old_column;
    {
        const auto scope = world.acquire_worldgen_sample_scope();
        world.ComputeHighWaterSeedColumn(
            old_column, IVec3(0, 0, 0), SHIELD_WorldSystem::WaterSeedSite::GenerationJob);
    }
    world.set_seed(778);
    EXPECT_GT(world.water_seed_terrain_generation(), before);
    EXPECT_EQ(world.water_seed_cache_resident_bytes(), 0u);
    ExpectColumnsMatchUncached(world, columns, "seed 778");
    HighWaterSeedInputs new_column;
    {
        const auto scope = world.acquire_worldgen_sample_scope();
        world.ComputeHighWaterSeedColumn(
            new_column, IVec3(0, 0, 0), SHIELD_WorldSystem::WaterSeedSite::GenerationJob);
    }
    EXPECT_NE(old_column.terrain, new_column.terrain);

    params.height_offset += 9.0f;
    world.set_params(params);
    ExpectColumnsMatchUncached(world, columns, "shifted height_offset");
}

TEST(WaterSeedColumnCache, SimultaneousRequestsForOneColumnAgree) {
    SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
    HighWaterSeedInputs expected;
    {
        const auto scope = world.acquire_worldgen_sample_scope();
        ComputeHighWaterSeedInputs(expected, IVec3(2, 0, -5), world);
    }
    constexpr int kThreads = 8;
    constexpr int kRounds = 6;
    std::vector<HighWaterSeedInputs> got(kThreads * kRounds);
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            while (!go.load(std::memory_order_acquire)) {}
            for (int r = 0; r < kRounds; ++r) {
                const auto scope = world.acquire_worldgen_sample_scope();
                world.ComputeHighWaterSeedColumn(got[static_cast<std::size_t>(t * kRounds + r)],
                                                 IVec3(2, r - 3, -5),
                                                 SHIELD_WorldSystem::WaterSeedSite::GenerationJob);
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& thread : threads)
        thread.join();
    for (const auto& column : got) {
        ASSERT_TRUE(column.ready.load(std::memory_order_acquire));
        EXPECT_EQ(column.terrain, expected.terrain);
        EXPECT_EQ(column.rest, expected.rest);
    }
    const auto work = world.water_seed_work();
    EXPECT_EQ(work.total_requested(), static_cast<std::uint64_t>(kThreads * kRounds));
    EXPECT_EQ(work.total_computed() + work.total_cache_hits(), work.total_requested());
    EXPECT_GE(work.total_computed(), 1u);
    // Once the threads are done nothing contends: the column is served from the cache.
    HighWaterSeedInputs again;
    {
        const auto scope = world.acquire_worldgen_sample_scope();
        world.ComputeHighWaterSeedColumn(
            again, IVec3(2, 7, -5), SHIELD_WorldSystem::WaterSeedSite::GenerationJob);
    }
    const auto after = world.water_seed_work();
    EXPECT_EQ(after.total_computed(), work.total_computed());
    EXPECT_EQ(after.total_cache_hits(), work.total_cache_hits() + 1u);
    EXPECT_EQ(again.terrain, expected.terrain);
    EXPECT_EQ(again.rest, expected.rest);
}

TEST(WaterSeedColumnCache, MemoryStaysWithinTheFixedBoundWhateverIsRequested) {
    WaterSeedColumnCache cache;
    EXPECT_EQ(cache.resident_bytes(), 0u);
    HighWaterSeedInputs inputs;
    inputs.terrain.fill(1.0f);
    for (std::int32_t x = -100; x < 100; ++x) {
        for (std::int32_t z = -100; z < 100; ++z)
            cache.store(x, z, 5, inputs);
    }
    EXPECT_EQ(cache.resident_bytes(), WaterSeedColumnCache::kMaxResidentBytes);
    EXPECT_EQ(WaterSeedColumnCache::kMaxPayloadBytes, 8u * 1024u * 1024u);
    EXPECT_LT(WaterSeedColumnCache::kMaxResidentBytes, 8u * 1024u * 1024u + 512u * 1024u);
    // A stale generation and the saturated sentinel never hit.
    HighWaterSeedInputs out;
    cache.store(0, 0, 5, inputs);
    EXPECT_TRUE(cache.lookup(0, 0, 5, out));
    EXPECT_FALSE(cache.lookup(0, 0, 6, out));
    cache.store(0, 0, std::numeric_limits<std::uint64_t>::max(), inputs);
    EXPECT_FALSE(cache.lookup(0, 0, std::numeric_limits<std::uint64_t>::max(), out));
    cache.clear();
    EXPECT_EQ(cache.resident_bytes(), 0u);
    EXPECT_FALSE(cache.lookup(0, 0, 5, out));
}

TEST(WaterSeedInputs, ScalarQueriesKeepZMajorXMinorAndRestBeforeTerrainOrder) {
    struct Query {
        float x;
        float z;
        bool terrain;
    };
    class RecordingSampler {
        mutable std::vector<Query> m_queries;

    public:
        const auto& queries() const {
            return m_queries;
        }
        float WaterLevelAt(float x, float z) const {
            m_queries.push_back({x, z, false});
            return 0;
        }
        float GetTerrainHeightAt(float x, float z) const {
            m_queries.push_back({x, z, true});
            return -1;
        }
    };
    const RecordingSampler sampler;
    HighWaterSeedInputs inputs;
    ComputeHighWaterSeedInputs(inputs, IVec3(-2, 0, 3), sampler);
    ASSERT_EQ(sampler.queries().size(), 512u);
    for (std::size_t cell = 0; cell < 256; ++cell) {
        const float x = -32.0f + (static_cast<float>(cell % 16) + 0.5f);
        const auto row = cell / 16;
        const float z = 48.0f + (static_cast<float>(row) + 0.5f);
        EXPECT_FLOAT_EQ(sampler.queries()[2 * cell].x, x);
        EXPECT_FLOAT_EQ(sampler.queries()[2 * cell].z, z);
        EXPECT_FALSE(sampler.queries()[2 * cell].terrain);
        EXPECT_FLOAT_EQ(sampler.queries()[2 * cell + 1].x, x);
        EXPECT_FLOAT_EQ(sampler.queries()[2 * cell + 1].z, z);
        EXPECT_TRUE(sampler.queries()[2 * cell + 1].terrain);
    }
}

TEST(WaterSeedInputs, StaleEditAndTerrainGenerationsAreDiscarded) {
    for (int mutation = 0; mutation < 4; ++mutation) {
        SeedFixture prepared;
        SeedFixture fallback;
        auto& chunk = *prepared.chunks().begin()->second;
        if (mutation == 0) {
            prepared.world().GenerateChunkData(chunk, 1);
            fallback.world().GenerateChunkData(*fallback.chunks().begin()->second, 1);
        }
        prepared.prepare(chunk);
        // Poison a completed old-generation result: accepting it must fail loudly.
        auto stale_inputs = chunk.take_water_seed_inputs();
        stale_inputs->terrain.fill(10000.0f);
        chunk.stage_water_seed_inputs(std::move(stale_inputs));
        if (mutation == 0) {
            constexpr std::size_t center = 8 + 8 * 17 + 8 * 17 * 17;
            const bool fill = chunk.sdf_data[center] >= 0;
            const auto coords = chunk.get_coords();
            const Vec3 center_pos(static_cast<float>(coords.x * CHUNK_SIZE_X + 8),
                                  8.0f,
                                  static_cast<float>(coords.z * CHUNK_SIZE_Z + 8));
            ASSERT_EQ(prepared.world().EditTerrainVoxel(center_pos, 2.0f, fill, nullptr), 1);
            ASSERT_EQ(fallback.world().EditTerrainVoxel(center_pos, 2.0f, fill, nullptr), 1);
        } else if (mutation == 3) {
            chunk.mark_voxel_data_dirty();
            fallback.chunks().begin()->second->mark_voxel_data_dirty();
            // Regeneration resets the far-LOD voxel revision, but must not
            // revive a water payload produced before the intervening edit.
            chunk.mark_sdf_generated_current_params();
            fallback.chunks().begin()->second->mark_sdf_generated_current_params();
            EXPECT_EQ(chunk.voxel_revision(), 0u);
        } else if (mutation == 1) {
            auto params = SeedParams();
            params.height_offset += 5.0f;
            prepared.world().set_params(params);
            fallback.world().set_params(params);
        } else {
            prepared.world().set_seed(778);
            fallback.world().set_seed(778);
        }
        prepared.tick();
        fallback.tick();
        EXPECT_EQ(prepared.water().dbg_seed_attribution().stale_columns, 1u);
        EXPECT_EQ(prepared.water().dbg_seed_attribution().fallback_columns, 1u);
        EXPECT_EQ(prepared.water().dbg_seed_attribution().precomputed_columns, 0u);
        EXPECT_FALSE(chunk.water_seed_inputs());
        ExpectSameWater(prepared, fallback);
    }
}

TEST(WaterSeedInputs, HighInitializationPreservesInlineRoundingAndCellLayout) {
    for (const bool precompute : {false, true}) {
        SeedFixture fixture;
        auto& chunk = *fixture.chunks().begin()->second;
        chunk.mark_voxel_data_dirty();
        chunk.is_water_sleeping.store(true);
        if (precompute)
            fixture.prepare(chunk);
        fixture.tick();
        ExpectInlineSeed(fixture, 16);
    }
}

// Live fallback seeding samples terrain in one batch per chunk. With hydraulic
// relief on, every cell must still carry GetTerrainHeightAt's exact bits, including
// the chunks on both sides of the x = 0 hydro-region seam.
TEST(WaterSeedInputs, BatchedFallbackTerrainMatchesScalarBitsWithHydro) {
    for (const int resolution : {2, 4, 8, 16}) {
        SeedFixture fixture(6);
        auto params = SeedParams();
        params.hydro_enabled = true;
        params.rivers_enabled = true;
        params.cliffs_enabled = true;
        fixture.world().set_params(params);
        fixture.water().SetSimResolution(resolution);
        ASSERT_EQ(fixture.water().sim_resolution(), resolution);
        for (const auto& [id, chunk] : fixture.chunks())
            chunk->is_water_sleeping.store(true);
        fixture.tick();
        if (resolution == HighWaterSeedInputs::kResolution) {
            EXPECT_EQ(fixture.water().dbg_seed_attribution().fallback_columns, 6u);
            EXPECT_EQ(fixture.water().dbg_seed_attribution().precomputed_columns, 0u);
        }
        const auto cells =
            static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
        for (const auto& [id, chunk] : fixture.chunks()) {
            ASSERT_TRUE(chunk->has_water_sim.load());
            ASSERT_TRUE(chunk->heightmap_data.empty());
            ASSERT_EQ(chunk->water_sim_terrain_height.size(), cells);
            ASSERT_EQ(chunk->water_bed_mm.size(), cells);
            const auto coords = chunk->get_coords();
            for (int z = 0; z < resolution; ++z) {
                for (int x = 0; x < resolution; ++x) {
                    const float wx = static_cast<float>(coords.x * CHUNK_SIZE_X) +
                                     (static_cast<float>(x) + 0.5f) *
                                         (CHUNK_SIZE_X / static_cast<float>(resolution));
                    const float wz = static_cast<float>(coords.z * CHUNK_SIZE_Z) +
                                     (static_cast<float>(z) + 0.5f) *
                                         (CHUNK_SIZE_Z / static_cast<float>(resolution));
                    const float terrain = fixture.world().GetTerrainHeightAt(wx, wz);
                    const auto cell =
                        static_cast<std::size_t>(z) * static_cast<std::size_t>(resolution) +
                        static_cast<std::size_t>(x);
                    EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk->water_sim_terrain_height[cell]),
                              std::bit_cast<std::uint32_t>(terrain));
                    EXPECT_EQ(chunk->water_bed_mm[cell],
                              static_cast<std::int32_t>(std::lround(terrain * 1000)));
                }
            }
        }
    }
}

// A 32-cell session grid is unreachable: the setter refuses it, the default is
// High, and session creation/loading select Medium or High. Exercise refusal via
// the public API; the scalar wiring suite directly checks the defensive predicate
// and seed_chunk_water guard for unsupported resolutions without selecting them.
TEST(WaterSeedInputs, RejectedResolutionBootAndLiveKeepConfiguredGridAndInlineHash) {
    JobSystem jobs;
    jobs.startup(2);
    for (const int resolution : {2, 4, 8, 16}) {
        for (const bool boot : {false, true}) {
            for (const bool staged : {false, true}) {
                SeedFixture accelerated(1, &jobs);
                SeedFixture inline_path;
                accelerated.water().SetSimResolution(resolution);
                inline_path.water().SetSimResolution(resolution);
                ASSERT_EQ(accelerated.water().sim_resolution(), resolution);
                accelerated.water().SetSimResolution(32);
                ASSERT_EQ(accelerated.water().sim_resolution(), resolution);
                ASSERT_EQ(inline_path.water().sim_resolution(), resolution);
                accelerated.water().SetBootSettleMode(boot);
                auto& chunk = *accelerated.chunks().begin()->second;
                chunk.is_water_sleeping.store(true);
                inline_path.chunks().begin()->second->is_water_sleeping.store(true);
                if (staged) {
                    accelerated.prepare(chunk);
                    auto inputs = chunk.take_water_seed_inputs();
                    // Even a published payload claiming the refused size is invalid.
                    inputs->resolution = 32;
                    inputs->terrain.fill(10000.0f);
                    inputs->rest.fill(-10000.0f);
                    chunk.stage_water_seed_inputs(std::move(inputs));
                }
                accelerated.tick();
                inline_path.tick();
                EXPECT_FALSE(chunk.water_seed_inputs());
                ExpectSameWater(accelerated, inline_path);
                ExpectInlineSeed(accelerated, resolution);
                ExpectInlineSeed(inline_path, resolution);
                // An empty initialization set preserves the seed on a later update.
                const auto seeded_hash = accelerated.world().debug_water_state_hash().hash;
                accelerated.tick();
                inline_path.tick();
                EXPECT_EQ(accelerated.world().debug_water_state_hash().hash, seeded_hash);
                ExpectSameWater(accelerated, inline_path);
            }
        }
    }
    jobs.shutdown();
}

TEST(WaterSeedInputs, UnpublishedPartialAndWrongResolutionInputsFallBackInBootAndLive) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool boot : {false, true}) {
        for (int payload = 0; payload < 4; ++payload) {
            SeedFixture prepared(1, &jobs);
            SeedFixture inline_path;
            prepared.water().SetBootSettleMode(boot);
            auto& chunk = *prepared.chunks().begin()->second;
            chunk.is_water_sleeping.store(true);
            inline_path.chunks().begin()->second->is_water_sleeping.store(true);
            prepared.prepare(chunk, false);
            auto inputs = chunk.take_water_seed_inputs();
            if (payload == 0) {
                // Unpublished data must not be read even if its resolution matches.
                inputs->resolution = 16;
            } else if (payload == 1) {
                const auto scope = prepared.world().acquire_worldgen_sample_scope();
                ComputeWaterSeedInputs(*inputs, chunk.get_coords(), 8, prepared.world());
                ASSERT_TRUE(inputs->ready_for(8));
            } else if (payload == 2) {
                const std::array<float, 63> partial{};
                ComputeWaterSeedInputs(*inputs, chunk.get_coords(), 8, prepared.world(), partial);
                EXPECT_FALSE(inputs->ready.load(std::memory_order_acquire));
            } else {
                // Published storage without resolution metadata is also invalid.
                inputs->ready.store(true, std::memory_order_release);
            }
            ASSERT_FALSE(inputs->ready_for(16));
            chunk.stage_water_seed_inputs(std::move(inputs));
            prepared.tick();
            inline_path.tick();
            EXPECT_FALSE(chunk.water_seed_inputs());
            EXPECT_EQ(prepared.water().dbg_seed_attribution().precomputed_columns, 0u);
            EXPECT_EQ(prepared.water().dbg_seed_attribution().fallback_columns, 1u);
            ExpectSameWater(prepared, inline_path);
            ExpectInlineSeed(prepared, 16);
        }
    }
    jobs.shutdown();
}

TEST(WaterSeedInputs, LakeDisabledBootAndLiveRetireInputsAndKeepInlineHash) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool boot : {false, true}) {
        for (const int resolution : {2, 4, 8, 16}) {
            SeedFixture prepared(1, &jobs);
            SeedFixture inline_path;
            auto params = SeedParams();
            params.lakes_enabled = false;
            prepared.world().set_params(params);
            inline_path.world().set_params(params);
            prepared.water().SetSimResolution(resolution);
            ASSERT_EQ(prepared.water().sim_resolution(), resolution);
            inline_path.water().SetSimResolution(resolution);
            ASSERT_EQ(inline_path.water().sim_resolution(), resolution);
            prepared.water().SetBootSettleMode(boot);
            auto& chunk = *prepared.chunks().begin()->second;
            chunk.is_water_sleeping.store(true);
            inline_path.chunks().begin()->second->is_water_sleeping.store(true);
            prepared.prepare(chunk, false);
            prepared.tick();
            inline_path.tick();
            EXPECT_FALSE(chunk.water_seed_inputs());
            EXPECT_EQ(prepared.water().dbg_seed_attribution().fallback_columns, 0u);
            EXPECT_EQ(prepared.water().dbg_seed_attribution().precomputed_columns, 0u);
            ExpectSameWater(prepared, inline_path);
            ExpectInlineSeed(prepared, resolution);
        }
    }
    jobs.shutdown();
}

TEST(WaterSeedInputs, InvalidSessionResolutionsLeaveTheConfiguredGridUnchanged) {
    for (const int configured : {2, 4, 8, 16}) {
        SeedFixture fixture;
        fixture.water().SetSimResolution(configured);
        ASSERT_EQ(fixture.water().sim_resolution(), configured);
        for (const int resolution : {std::numeric_limits<int>::min(),
                                     -1,
                                     0,
                                     1,
                                     3,
                                     17,
                                     31,
                                     32,
                                     33,
                                     64,
                                     std::numeric_limits<int>::max()}) {
            fixture.water().SetSimResolution(resolution);
            EXPECT_EQ(fixture.water().sim_resolution(), configured);
        }
    }
}

TEST(WaterSeedInputs, SavedUltraChunkRestoresAndMigratesWithoutSelectingUltraSession) {
    WorldStreamingState saved;
    const auto chunk = saved.get_or_create_chunk(IVec3(0));
    ASSERT_TRUE(chunk);
    chunk->has_water_sim.store(true);
    chunk->current_water_resolution.store(32);
    // The saved grid is bounded to Ultra's 1024 cells; no solver step runs at 32.
    constexpr std::size_t kSavedCells = 32u * 32u;
    chunk->water_level_data.assign(kSavedCells, 2.0f);
    chunk->water_flow_data.assign(kSavedCells, Vec2(0.0f));
    chunk->water_sim_terrain_height.assign(kSavedCells, 1.0f);
    chunk->water_bed_mm.assign(kSavedCells, 1000);
    chunk->water_depth_mm.assign(kSavedCells, 1000);
    chunk->water_edge_flux.assign(2u * kSavedCells, 0);
    const auto snapshot = Persistence::SerializeWorldStreamingStateSnapshotJson(saved);
    for (const int resolution : {8, 16}) {
        WorldStreamingState restored;
        std::vector<std::string> errors;
        ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(snapshot, restored, errors));
        ASSERT_TRUE(errors.empty());
        const auto chunks = restored.snapshot_chunks();
        ASSERT_EQ(chunks.size(), 1u);
        ASSERT_TRUE(chunks.front());
        const auto& loaded = *chunks.front();
        ASSERT_EQ(loaded.current_water_resolution.load(), 32);
        EXPECT_EQ(loaded.water_depth_mm, chunk->water_depth_mm);
        SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
        WaterSystem water(nullptr, &world);
        water.SetSimResolution(resolution);
        ASSERT_EQ(water.sim_resolution(), resolution);
        world.SetWaterSystem(&water);
        ASSERT_TRUE(world.adopt_streamed_chunk(chunks.front()));
        EXPECT_EQ(world.MigrateWaterSimResolution(), 1u);
        EXPECT_EQ(water.sim_resolution(), resolution);
        EXPECT_EQ(loaded.current_water_resolution.load(), resolution);
        const auto cells =
            static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
        EXPECT_EQ(loaded.water_depth_mm, (std::vector<std::int32_t>(cells, 1000)));
        EXPECT_EQ(loaded.water_bed_mm, (std::vector<std::int32_t>(cells, 1000)));
        EXPECT_EQ(world.MigrateWaterSimResolution(), 0u);
    }
}

// An independent Q8 coordinate oracle: round the whole coordinate first, then
// form its four weights. Signed rounding is expressed through quotient/remainder.
std::vector<std::int32_t>
MigratedWaterOracle(const std::vector<std::int32_t>& source, int old_res, int new_res) {
    std::vector<std::int32_t> result(static_cast<std::size_t>(new_res * new_res));
    for (int z = 0; z < new_res; ++z) {
        for (int x = 0; x < new_res; ++x) {
            const auto coordinate = [=](int value) {
                return (2 * value * (old_res - 1) * 256 + new_res - 1) / (2 * (new_res - 1));
            };
            const int qx = coordinate(x);
            const int qz = coordinate(z);
            std::int64_t sum = 0;
            for (int dz = 0; dz != 2; ++dz) {
                for (int dx = 0; dx != 2; ++dx) {
                    const int sx = std::min(old_res - 1, qx / 256 + dx);
                    const int sz = std::min(old_res - 1, qz / 256 + dz);
                    const int wx = dx ? qx % 256 : 256 - qx % 256;
                    const int wz = dz ? qz % 256 : 256 - qz % 256;
                    sum += static_cast<std::int64_t>(
                               source[static_cast<std::size_t>(sz * old_res + sx)]) *
                           wx * wz;
                }
            }
            result[static_cast<std::size_t>(z * new_res + x)] =
                static_cast<std::int32_t>(sum / 65536 + (sum % 65536 >= 32768   ? 1
                                                         : sum % 65536 < -32768 ? -1
                                                                                : 0));
        }
    }
    return result;
}

std::vector<std::int32_t>
MigratedDepthOracle(const std::vector<std::int32_t>& source, int old_res, int new_res) {
    std::vector<std::int32_t> result(static_cast<std::size_t>(new_res * new_res));
    const int covered_side = std::max(1, old_res / new_res);
    const int covered_area = covered_side * covered_side;
    std::int64_t cumulative = 0;
    std::int64_t rounded_previous = 0;
    for (int z = 0; z < new_res; ++z) {
        for (int x = 0; x < new_res; ++x) {
            // Integrate each destination footprint, then difference rounded
            // cumulative volume. Refinement's footprint lies in one source cell.
            for (int sz = z * old_res / new_res; sz < z * old_res / new_res + covered_side; ++sz) {
                for (int sx = x * old_res / new_res; sx < x * old_res / new_res + covered_side;
                     ++sx) {
                    cumulative += std::max(0, source[static_cast<std::size_t>(sz * old_res + sx)]);
                }
            }
            const auto rounded = (cumulative + covered_area / 2) / covered_area;
            result[static_cast<std::size_t>(z * new_res + x)] =
                static_cast<std::int32_t>(rounded - rounded_previous);
            rounded_previous = rounded;
        }
    }
    return result;
}

TEST(WaterSeedInputs, MigrationKeepsInt32ExtremesInBothDirections) {
    constexpr std::int32_t kMax = std::numeric_limits<std::int32_t>::max();
    constexpr std::int32_t kMin = std::numeric_limits<std::int32_t>::min();
    for (const int old_res : {2, 8, 16}) {
        for (const int new_res : {2, 8, 16}) {
            if (old_res == new_res) {
                continue;
            }
            SCOPED_TRACE(::testing::Message() << old_res << " -> " << new_res);
            for (const auto bed : {kMin, kMax}) {
                SCOPED_TRACE(bed);
                SeedFixture fixture;
                fixture.water().SetSimResolution(old_res);
                fixture.tick();
                auto& chunk = *fixture.chunks().begin()->second;
                const auto old_cells = static_cast<std::size_t>(old_res * old_res);
                ASSERT_EQ(chunk.water_bed_mm.size(), old_cells);
                ASSERT_EQ(chunk.water_depth_mm.size(), old_cells);
                chunk.water_bed_mm.assign(old_cells, bed);
                chunk.water_depth_mm.assign(old_cells, kMax);
                fixture.water().SetSimResolution(new_res);
                ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
                const auto new_cells = static_cast<std::size_t>(new_res * new_res);
                // In all six resolution pairs, bilinear weights sum to 65536.
                // A constant grid stays constant, even at either signed extreme;
                // only depths have a nonnegative contract. Mirrors use a wide sum.
                EXPECT_EQ(chunk.water_bed_mm, std::vector<std::int32_t>(new_cells, bed));
                EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(new_cells, kMax));
                const float surface =
                    static_cast<float>(static_cast<std::int64_t>(bed) + kMax) / 1000.0f;
                EXPECT_EQ(chunk.water_level_data, std::vector<float>(new_cells, surface));
                // Exercise the migrated bed through the real sink and mirror passes,
                // including 0 - INT32_MIN (one beyond the representable depth range).
                fixture.water().SetHydrology(true, 0, 0);
                chunk.is_water_sleeping.store(false);
                fixture.tick();
                EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(new_cells, kMax));
                EXPECT_EQ(chunk.water_level_data, std::vector<float>(new_cells, surface));
                EXPECT_EQ(fixture.water().dbg_last_sink_mm(), 0);
                EXPECT_TRUE(fixture.water().dbg_mass_ok());
            }
        }
    }
}

TEST(WaterSeedInputs, SolverBoundsSourcesNegativeDepthsAndActivityDelta) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int32_t>::min();
    for (const int resolution : {2, 8, 16}) {
        SeedFixture fixture;
        fixture.water().SetSimResolution(resolution);
        fixture.tick();
        auto& chunk = *fixture.chunks().begin()->second;
        const auto cells = chunk.water_depth_mm.size();
        for (const auto initial : {kMin, -1, 0, kMax - 1, kMax}) {
            chunk.water_bed_mm.assign(cells, kMax);
            chunk.water_depth_mm.assign(cells, initial);
            chunk.water_edge_flux.assign(2 * cells, 0);
            fixture.water().SetHydrology(true, kMax, 0);
            chunk.is_water_sleeping.store(false);
            fixture.tick();
            EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, kMax));
            EXPECT_FLOAT_EQ(chunk.max_water_delta_last_tick,
                            static_cast<float>(static_cast<std::int64_t>(kMax) - initial) /
                                1000.0f);
            EXPECT_TRUE(fixture.water().dbg_mass_ok());
            EXPECT_EQ(fixture.water().dbg_last_source_mm(),
                      (static_cast<std::int64_t>(kMax) - initial) *
                          static_cast<std::int64_t>(cells));
        }
        for (const auto initial : {kMax - 24, kMax - 23, kMax}) {
            chunk.water_depth_mm.assign(cells, initial);
            chunk.water_src_mm.assign(cells, 24);
            fixture.water().SetHydrology(false, 0, 0);
            chunk.is_water_sleeping.store(false);
            fixture.tick();
            EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, kMax));
            EXPECT_EQ(fixture.water().dbg_last_source_mm(),
                      static_cast<std::int64_t>(kMax - initial) * static_cast<std::int64_t>(cells));
            EXPECT_TRUE(fixture.water().dbg_mass_ok());
        }
        chunk.water_src_mm.assign(cells, kMin);
        chunk.is_water_sleeping.store(false);
        fixture.tick();
        EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, kMax));
        EXPECT_EQ(fixture.water().dbg_last_source_mm(), 0);
        for (const auto bed : {kMin, kMin + 1, -1, 0, kMax}) {
            chunk.water_bed_mm.assign(cells, bed);
            chunk.water_depth_mm.assign(cells, kMax);
            fixture.water().SetHydrology(true, 0, kMax);
            chunk.is_water_sleeping.store(false);
            fixture.tick();
            const auto expected = bed <= kMin + 1 ? kMax : (bed == -1 ? 1 : 0);
            EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, expected));
            EXPECT_TRUE(fixture.water().dbg_mass_ok());
        }
    }
}

TEST(WaterSeedInputs, InternalAccumulationSaturatesOnceAndCountsExcessAsSink) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    for (const int resolution : {2, 8, 16}) {
        // These surface differences produce one mm on each of the corner's two incoming edges.
        const int bed_step = resolution == 2 ? 512 : (resolution == 8 ? 32 : 8);
        for (const int room : {2, 1}) {
            SeedFixture fixture;
            fixture.water().SetSimResolution(resolution);
            fixture.water().SetHydrology(true, 0, 0);
            fixture.tick();
            auto& chunk = *fixture.chunks().begin()->second;
            chunk.water_bed_mm.assign(chunk.water_bed_mm.size(), 1 + bed_step);
            chunk.water_bed_mm.back() = 1;
            chunk.water_depth_mm.assign(chunk.water_depth_mm.size(), kMax - room);
            chunk.water_edge_flux.assign(chunk.water_edge_flux.size(), 0);
            chunk.is_water_sleeping.store(false);
            fixture.tick();
            EXPECT_EQ(chunk.water_depth_mm.back(), kMax);
            EXPECT_EQ(fixture.water().dbg_last_sink_mm(), room == 2 ? 0 : 1);
            EXPECT_TRUE(fixture.water().dbg_mass_ok());
        }
        for (const auto momentum : {std::numeric_limits<std::int32_t>::min(), 0, kMax}) {
            SeedFixture fixture;
            fixture.water().SetSimResolution(resolution);
            fixture.water().SetHydrology(true, 0, 0);
            fixture.tick();
            auto& chunk = *fixture.chunks().begin()->second;
            chunk.water_bed_mm.assign(chunk.water_bed_mm.size(), kMax);
            chunk.water_depth_mm.assign(chunk.water_depth_mm.size(), kMax);
            chunk.water_edge_flux.assign(chunk.water_edge_flux.size(), momentum);
            chunk.water_bed_mm[0] = 0;
            chunk.is_water_sleeping.store(false);
            fixture.tick();
            EXPECT_EQ(chunk.water_depth_mm[0], 0); // sea sink follows the saturation sink
            EXPECT_GE(fixture.water().dbg_last_sink_mm(), kMax);
            EXPECT_TRUE(fixture.water().dbg_mass_ok());
            for (const auto depth : chunk.water_depth_mm)
                EXPECT_GE(depth, 0);
            for (const auto flux : chunk.water_edge_flux) {
                EXPECT_GE(flux, -2000000000);
                EXPECT_LE(flux, 2000000000);
            }
        }
    }
}

TEST(WaterSeedInputs, SeamTransferRespectsReceiverLimitInBothDirectionsAndMapOrders) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    for (const int resolution : {2, 8, 16}) {
        for (const bool reverse_flow : {false, true}) {
            for (const int room : {0, 1}) {
                SeedFixture a(2);
                SeedFixture b(2);
                for (auto* fixture : {&a, &b}) {
                    fixture->water().SetSimResolution(resolution);
                    fixture->water().SetHydrology(true, 0, 0);
                    fixture->tick();
                    for (const auto& [id, chunk] : fixture->chunks()) {
                        (void)id;
                        const bool donor = (chunk->get_coords().x == -4) != reverse_flow;
                        chunk->water_bed_mm.assign(chunk->water_bed_mm.size(), donor ? kMax : 1);
                        chunk->water_depth_mm.assign(chunk->water_depth_mm.size(),
                                                     donor ? kMax : kMax - room);
                        chunk->water_edge_flux.assign(chunk->water_edge_flux.size(), 0);
                        chunk->is_water_sleeping.store(false);
                    }
                }
                std::unordered_map<ChunkID, std::shared_ptr<Chunk>> reverse_chunks;
                std::vector<ChunkID> ids;
                for (const auto& [id, chunk] : b.chunks()) {
                    (void)chunk;
                    ids.push_back(id);
                }
                for (auto it = ids.rbegin(); it != ids.rend(); ++it)
                    reverse_chunks.emplace(*it, b.chunks().at(*it));
                entt::registry registry;
                a.tick();
                b.water().update(registry, reverse_chunks);
                ExpectSameWater(a, b);
                for (const auto& [id, chunk] : a.chunks()) {
                    (void)id;
                    const bool donor = (chunk->get_coords().x == -4) != reverse_flow;
                    const bool east = chunk->get_coords().x == -4;
                    for (int z = 0; z < resolution; ++z) {
                        const auto index =
                            static_cast<std::size_t>(z * resolution + (east ? resolution - 1 : 0));
                        EXPECT_EQ(chunk->water_depth_mm[index], donor ? kMax - room : kMax);
                    }
                }
                EXPECT_TRUE(a.water().dbg_mass_ok());
            }
        }
    }
}

TEST(WaterSeedInputs, BedEditsSaturateAtBothSignedLimits) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int32_t>::min();
    for (const int resolution : {2, 8, 16}) {
        SeedFixture fixture;
        fixture.water().SetSimResolution(resolution);
        fixture.tick();
        auto& chunk = *fixture.chunks().begin()->second;
        const auto cells = chunk.water_bed_mm.size();
        const Vec3 center = Vec3(chunk.get_coords() * IVec3(16, 0, 16)) + Vec3(8, 0, 8);
        for (const bool lower : {false, true}) {
            chunk.water_bed_mm.assign(cells, lower ? kMin + 1 : kMax - 1);
            for (int edit = 0; edit < 2; ++edit) {
                EXPECT_EQ(fixture.water().EditTerrainBed(center, lower ? -1 : 1, 16.0f),
                          resolution * resolution);
                EXPECT_EQ(chunk.water_bed_mm,
                          std::vector<std::int32_t>(cells, lower ? kMin : kMax));
            }
            // A full-range command must also widen before adding.
            fixture.water().EditTerrainBed(center, lower ? kMin : kMax, 16.0f);
            EXPECT_EQ(chunk.water_bed_mm, std::vector<std::int32_t>(cells, lower ? kMin : kMax));
        }
    }
}

TEST(WaterSeedInputs, ExternalSourcesAndDisplacementsBoundQuantizationAndMirrors) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int32_t>::min();
    SeedFixture fixture;
    fixture.water().SetSimResolution(8);
    fixture.water().SetHydrology(true, 0, 0);
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    const auto cells = chunk.water_depth_mm.size();
    const Vec3 base = Vec3(chunk.get_coords() * IVec3(16, 0, 16));
    const Vec3 center = base + Vec3(7, 0, 7);
    const auto center_index = std::size_t{3 * 8 + 3};
    chunk.water_bed_mm.assign(cells, kMax);
    // At the center, 0.1 m^3 / (4 m^2 * 25 cells) is exactly one rounded mm.
    for (const auto initial : {kMax - 1, kMax}) {
        chunk.water_depth_mm.assign(cells, initial);
        fixture.water().apply_displacement(center, 0.1f);
        EXPECT_EQ(chunk.water_depth_mm[center_index], kMax);
        EXPECT_FLOAT_EQ(chunk.water_level_data[center_index],
                        static_cast<float>(std::int64_t{2} * kMax) / 1000.0f);
    }
    for (const auto volume : {std::numeric_limits<float>::max(),
                              std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::max(),
                              -std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::quiet_NaN()}) {
        chunk.water_depth_mm.assign(cells, kMax);
        fixture.water().apply_displacement(center, volume);
        const auto expected = volume < 0 ? 0 : kMax;
        EXPECT_EQ(chunk.water_depth_mm[center_index], expected);
    }
    for (const auto rate : {std::numeric_limits<float>::max(),
                            std::numeric_limits<float>::infinity(),
                            -std::numeric_limits<float>::infinity(),
                            std::numeric_limits<float>::quiet_NaN()}) {
        entt::registry registry;
        for (int z = 0; z < 8; ++z) {
            for (int x = 0; x < 8; ++x) {
                const auto entity = registry.create();
                registry.emplace<Components::TransformComponent>(entity).position =
                    base + Vec3(2 * x + 1, 0, 2 * z + 1);
                registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = rate;
            }
        }
        chunk.water_depth_mm.assign(cells, kMax - 1);
        chunk.is_water_sleeping.store(false);
        const auto injected_before = fixture.water().debug_source_injected_mm();
        fixture.water().update(registry, fixture.chunks());
        const auto expected = rate > 0 ? kMax : kMax - 1;
        EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, expected));
        EXPECT_EQ(fixture.water().debug_source_injected_mm() - injected_before,
                  rate > 0 ? static_cast<std::int64_t>(cells) : 0);
    }
    // Normalization and a negative displacement must not overflow on d + INT32_MIN.
    chunk.water_depth_mm.assign(cells, kMin);
    fixture.water().apply_displacement(center, -std::numeric_limits<float>::max());
    EXPECT_EQ(chunk.water_depth_mm[center_index], 0);
}

TEST(WaterSeedInputs, NegativeSavedDepthSourcesIgnoreEntityInsertionOrder) {
    constexpr auto kMin = std::numeric_limits<std::int32_t>::min();
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    SeedFixture first;
    SeedFixture second;
    const std::array<SeedFixture*, 2> fixtures{&first, &second};
    for (std::size_t order = 0; order < fixtures.size(); ++order) {
        auto& fixture = *fixtures[order];
        fixture.water().SetSimResolution(8);
        fixture.water().SetHydrology(true, 0, 0);
        fixture.tick();
        auto& chunk = *fixture.chunks().begin()->second;
        const auto cells = chunk.water_depth_mm.size();
        chunk.water_bed_mm.assign(cells, kMax);
        chunk.water_depth_mm.assign(cells, kMin);
        chunk.water_edge_flux.assign(2 * cells, 0);
        chunk.is_water_sleeping.store(false);
        const Vec3 base = Vec3(chunk.get_coords() * IVec3(16, 0, 16));
        entt::registry registry;
        // Two positive sources per cell must sum to three mm even on a negative saved depth.
        for (int z = 0; z < 8; ++z) {
            for (int x = 0; x < 8; ++x) {
                for (int source = 0; source < 2; ++source) {
                    const auto entity = registry.create();
                    registry.emplace<Components::TransformComponent>(entity).position =
                        base + Vec3(2 * x + 1, 0, 2 * z + 1);
                    const int millimetres = order == 0 ? source + 1 : 2 - source;
                    registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate =
                        static_cast<float>(millimetres) * 4.0f / (SECONDS_PER_TICK * 1000.0f);
                }
            }
        }
        fixture.water().update(registry, fixture.chunks());
        EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, 3));
        EXPECT_EQ(fixture.water().debug_source_injected_mm(),
                  static_cast<std::int64_t>(cells) * (std::int64_t{3} - kMin));
    }
    ExpectSameWater(first, second);
}

TEST(WaterSeedInputs, SeedAndLegacyQuantizationBoundExtremeSurfaces) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int32_t>::min();
    for (const auto height : {2147483.0f,
                              2147484.0f,
                              -2147483.0f,
                              -2147484.0f,
                              std::numeric_limits<float>::max(),
                              -std::numeric_limits<float>::max(),
                              std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::quiet_NaN()}) {
        SeedFixture fixture;
        auto& chunk = *fixture.chunks().begin()->second;
        auto inputs = std::make_shared<HighWaterSeedInputs>();
        inputs->generation = {fixture.world().water_seed_terrain_generation(),
                              chunk.water_seed_edit_generation()};
        ComputeHighWaterSeedInputs(*inputs, chunk.get_coords(), fixture.world());
        inputs->terrain.fill(height);
        inputs->rest.fill(0.0f);
        chunk.stage_water_seed_inputs(std::move(inputs));
        fixture.tick();
        const auto bed = height > 2147483.0f    ? kMax
                         : height < -2147483.0f ? kMin
                         : std::isnan(height)
                             ? 0
                             : static_cast<std::int32_t>(std::round(height * 1000));
        EXPECT_EQ(chunk.water_bed_mm, std::vector<std::int32_t>(256, bed));
        for (const auto depth : chunk.water_depth_mm)
            EXPECT_GE(depth, 0);
        // Legacy seeding uses the same bounded conversion, independently of the bed.
        chunk.water_bed_mm.clear();
        chunk.water_depth_mm.clear();
        chunk.water_level_data.assign(256, height);
        chunk.water_flow_data.assign(256, Vec2(0));
        ASSERT_TRUE(fixture.water().ResizeSimulationGrid(chunk, Systems::WaterDetailLevel::Medium));
        for (const auto depth : chunk.water_depth_mm) {
            EXPECT_GE(depth, 0);
            if (std::isfinite(height) && height > 2147484.0f) {
                EXPECT_EQ(depth, kMax);
            }
            if (height < -2147484.0f || std::isnan(height)) {
                EXPECT_EQ(depth, 0);
            }
        }
    }
}

TEST(WaterSeedInputs, MaximumWeatherRainSaturatesAtTheDepthLimit) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    SeedFixture fixture;
    fixture.water().SetSimResolution(2);
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    const Vec3 base = Vec3(chunk.get_coords() * IVec3(16, 0, 16));
    // This seed places two overlapping storms near the anchor by tick 270.
    Systems::WeatherSystem weather(719);
    bool saturated_rain = false;
    // A bounded schedule search uses only production weather, with no mutable test seam.
    for (std::uint64_t tick = 1; tick <= 512 && !saturated_rain; ++tick) {
        weather.Update(tick, base + Vec3(8, 0, 8), nullptr);
        for (int z = 0; z < 2; ++z)
            for (int x = 0; x < 2; ++x)
                saturated_rain |=
                    weather.PrecipitationAt(base + Vec3(8 * x + 4, 0, 8 * z + 4)) == 1.0f;
    }
    ASSERT_TRUE(saturated_rain);
    fixture.water().SetWeatherRain(&weather, kMax);
    fixture.water().SetHydrology(true, 0, 0);
    for (const auto initial : {kMax - 1, kMax}) {
        chunk.water_bed_mm.assign(4, kMax);
        chunk.water_depth_mm.assign(4, initial);
        chunk.water_edge_flux.assign(8, 0);
        chunk.is_water_sleeping.store(false);
        fixture.tick();
        EXPECT_TRUE(fixture.water().dbg_mass_ok());
        for (const auto depth : chunk.water_depth_mm)
            EXPECT_GE(depth, initial);
        EXPECT_LE(fixture.water().dbg_last_source_mm(), 4);
        if (initial == kMax - 1) {
            EXPECT_GE(fixture.water().dbg_last_source_mm(), 1);
        }
    }
}

TEST(WaterSeedInputs, WorldSurfaceProbesAndPersistenceKeepWideSurface) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    SeedFixture fixture;
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    chunk.water_bed_mm.assign(256, kMax);
    chunk.water_depth_mm.assign(256, kMax);
    chunk.water_edge_flux.assign(512, std::numeric_limits<std::int32_t>::min());
    chunk.sdf_data.resize(17u * 17u * 17u);
    const float surface = static_cast<float>(std::int64_t{2} * kMax) / 1000.0f;
    // Diagnostics require editable terrain at the bed, independently of the
    // Y=0 water owner (issue #478). Keep the wide-surface arithmetic exercised.
    EXPECT_EQ(fixture.world().debug_deepest_water_pos(nullptr), Vec3(0));
    auto terrain = std::make_shared<Chunk>(IVec3(
        chunk.get_coords().x,
        SHIELD_WorldSystem::world_to_chunk_coords(Vec3(0, static_cast<float>(kMax) / 1000.0f, 0)).y,
        chunk.get_coords().z));
    terrain->sdf_data.assign(17u * 17u * 17u, 1.0f);
    ASSERT_TRUE(fixture.world().adopt_streamed_chunk(terrain));
    EXPECT_FLOAT_EQ(fixture.world().debug_deepest_water_pos(nullptr).y, surface);
    Vec3 water_pos(0);
    float land_x = 0, land_z = 0, water_surface = 0, bank_height = 0;
    EXPECT_FALSE(fixture.world().debug_find_shoreline(
        water_pos, land_x, land_z, water_surface, bank_height));
    chunk.water_bed_mm.assign(256, std::numeric_limits<std::int32_t>::min());
    WorldStreamingState saved;
    ASSERT_TRUE(saved.insert_chunk(fixture.chunks().begin()->second));
    WorldStreamingState restored;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(
        Persistence::SerializeWorldStreamingStateSnapshotJson(saved), restored, errors));
    const auto loaded = restored.snapshot_chunks();
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded.front()->water_bed_mm, chunk.water_bed_mm);
    EXPECT_EQ(loaded.front()->water_depth_mm, chunk.water_depth_mm);
    EXPECT_EQ(loaded.front()->water_edge_flux, chunk.water_edge_flux);
    SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
    WaterSystem water(nullptr, &world);
    ASSERT_TRUE(world.adopt_streamed_chunk(loaded.front()));
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{
        {loaded.front()->get_id(), loaded.front()}};
    water.SetHydrology(true, 0, 0);
    entt::registry registry;
    loaded.front()->is_water_sleeping.store(false);
    water.update(registry, chunks);
    EXPECT_EQ(loaded.front()->water_depth_mm, chunk.water_depth_mm);
    EXPECT_EQ(water.dbg_last_sink_mm(), 0);
    EXPECT_TRUE(water.dbg_mass_ok());
}

TEST(WaterSeedInputs, SavedIntegerCellsSaturateBeforeNarrowingAndRefuseNonintegers) {
    constexpr auto kMax = std::numeric_limits<std::int32_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int32_t>::min();
    WorldStreamingState saved;
    ASSERT_TRUE(saved.get_or_create_chunk(IVec3(0)));
    const auto original =
        nlohmann::json::parse(Persistence::SerializeWorldStreamingStateSnapshotJson(saved));
    for (const auto* field : {"water_bed_mm", "water_depth_mm", "water_edge_flux"}) {
        auto snapshot = original;
        snapshot["chunks"][0][field] = {kMin,
                                        kMax,
                                        std::int64_t{kMin} - 1,
                                        std::int64_t{kMax} + 1,
                                        std::numeric_limits<std::int64_t>::min(),
                                        std::numeric_limits<std::uint64_t>::max()};
        WorldStreamingState loaded;
        std::vector<std::string> errors;
        EXPECT_TRUE(Persistence::ValidateWorldStreamingChunkFormatJson(snapshot["chunks"][0].dump(),
                                                                       errors));
        ASSERT_TRUE(
            Persistence::LoadWorldStreamingStateSnapshotJson(snapshot.dump(), loaded, errors));
        const auto restored = loaded.find_chunk(IVec3(0));
        if (!restored) {
            FAIL() << "Loaded water chunk is absent";
            return;
        }
        const auto& grid = std::string_view(field) == "water_bed_mm" ? restored->water_bed_mm
                           : std::string_view(field) == "water_depth_mm"
                               ? restored->water_depth_mm
                               : restored->water_edge_flux;
        EXPECT_EQ(grid, (std::vector<std::int32_t>{kMin, kMax, kMin, kMax, kMin, kMax}));
        for (const auto& invalid : {nlohmann::json{1e38},
                                    nlohmann::json{"bad"},
                                    nlohmann::json{nullptr},
                                    nlohmann::json{true},
                                    nlohmann::json(1),
                                    nlohmann::json(nullptr),
                                    nlohmann::json::object()}) {
            snapshot["chunks"][0][field] = invalid;
            errors.clear();
            EXPECT_FALSE(
                Persistence::LoadWorldStreamingStateSnapshotJson(snapshot.dump(), loaded, errors));
            EXPECT_TRUE(loaded.empty());
            EXPECT_FALSE(errors.empty());
            errors.clear();
            EXPECT_FALSE(Persistence::ValidateWorldStreamingChunkFormatJson(
                snapshot["chunks"][0].dump(), errors));
        }
        snapshot["chunks"][0][field] = nlohmann::json::array();
        errors.clear();
        EXPECT_TRUE(
            Persistence::LoadWorldStreamingStateSnapshotJson(snapshot.dump(), loaded, errors));
    }
    auto no_flux = original;
    no_flux["chunks"][0].erase("water_edge_flux");
    no_flux["chunks"][0]["water_depth_mm"] = {kMax, 0};
    WorldStreamingState loaded;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(no_flux.dump(), loaded, errors));
    const auto restored = loaded.find_chunk(IVec3(0));
    if (!restored) {
        FAIL() << "Loaded water chunk is absent";
        return;
    }
    EXPECT_EQ(restored->water_edge_flux, std::vector<std::int32_t>(4, 0));
}

TEST(WaterSeedInputs, NegativeLegacyDepthMigratesToZero) {
    for (const int old_res : {2, 8, 16}) {
        for (const int new_res : {2, 8, 16}) {
            if (old_res == new_res) {
                continue;
            }
            SCOPED_TRACE(::testing::Message() << old_res << " -> " << new_res);
            SeedFixture fixture;
            fixture.water().SetSimResolution(old_res);
            fixture.tick();
            auto& chunk = *fixture.chunks().begin()->second;
            const auto old_cells = static_cast<std::size_t>(old_res * old_res);
            ASSERT_EQ(chunk.water_bed_mm.size(), old_cells);
            ASSERT_EQ(chunk.water_depth_mm.size(), old_cells);
            chunk.water_bed_mm.assign(old_cells, -1000);
            chunk.water_depth_mm.assign(old_cells, std::numeric_limits<std::int32_t>::min());
            fixture.water().SetSimResolution(new_res);
            ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
            const auto new_cells = static_cast<std::size_t>(new_res * new_res);
            EXPECT_EQ(chunk.water_bed_mm, std::vector<std::int32_t>(new_cells, -1000));
            EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(new_cells, 0));
            EXPECT_EQ(chunk.water_level_data, std::vector<float>(new_cells, -1.0f));
        }
    }
}

TEST(WaterSeedInputs, EditedChannelAndDamSurviveMigrationAndSavedContinuation) {
    // Every supported session resolution, both directions and identity controls.
    for (const int old_res : {2, 4, 8, 16}) {
        for (const int new_res : {2, 4, 8, 16}) {
            SCOPED_TRACE(::testing::Message() << old_res << " -> " << new_res);
            SeedFixture fixture;
            fixture.water().SetSimResolution(old_res);
            fixture.tick(); // also binds EditTerrainBed's active resident set
            auto& chunk = *fixture.chunks().begin()->second;
            const auto coords = chunk.get_coords();
            const float origin_x = static_cast<float>(coords.x * CHUNK_SIZE_X);
            const float origin_z = static_cast<float>(coords.z * CHUNK_SIZE_Z);
            const auto terrain = chunk.water_sim_terrain_height;
            const auto initial_beds = chunk.water_bed_mm;
            ASSERT_EQ(initial_beds.size(), static_cast<std::size_t>(old_res * old_res));
            ASSERT_GT(fixture.water().EditTerrainBed({origin_x, 0, origin_z + 8}, -4000, 8), 0);
            ASSERT_GT(fixture.water().EditTerrainBed({origin_x + 16, 0, origin_z + 8}, 4000, 8), 0);
            EXPECT_EQ(chunk.water_sim_terrain_height, terrain); // edits do not alter terrain
            const auto beds = chunk.water_bed_mm;
            const auto depths = chunk.water_depth_mm;
            const auto flux = chunk.water_edge_flux;
            ASSERT_LT(beds.front(), initial_beds.front());
            ASSERT_GT(beds.back(), initial_beds.back());
            // Persist the edited old grid, then migrate on load and compare
            // four real solver steps with the uninterrupted migrated control.
            WorldStreamingState saved;
            const auto saved_chunk = saved.get_or_create_chunk(coords);
            saved_chunk->has_water_sim.store(true);
            saved_chunk->current_water_resolution.store(old_res);
            saved_chunk->water_bed_mm = chunk.water_bed_mm;
            saved_chunk->water_depth_mm = chunk.water_depth_mm;
            saved_chunk->water_level_data = chunk.water_level_data;
            saved_chunk->water_flow_data = chunk.water_flow_data;
            saved_chunk->water_sim_terrain_height = chunk.water_sim_terrain_height;
            saved_chunk->water_edge_flux = chunk.water_edge_flux;
            saved_chunk->is_water_sleeping.store(chunk.is_water_sleeping.load());
            saved_chunk->max_water_delta_last_tick = chunk.max_water_delta_last_tick;
            saved_chunk->ticks_below_threshold = chunk.ticks_below_threshold;
            saved_chunk->water_mesh_dirty_ticks = chunk.water_mesh_dirty_ticks;
            fixture.water().SetSimResolution(new_res);
            EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()),
                      old_res == new_res ? 0u : 1u);
            EXPECT_EQ(chunk.water_bed_mm, MigratedWaterOracle(beds, old_res, new_res));
            EXPECT_EQ(chunk.water_depth_mm, MigratedDepthOracle(depths, old_res, new_res));
            const auto old_mass = std::accumulate(depths.begin(), depths.end(), std::int64_t{0});
            const auto new_mass = std::accumulate(
                chunk.water_depth_mm.begin(), chunk.water_depth_mm.end(), std::int64_t{0});
            // Volume is depth times cell area. Only one destination-cell mm
            // quantum can be rounded, regardless of the number of cells.
            EXPECT_LE(std::abs(new_mass * old_res * old_res - old_mass * new_res * new_res),
                      old_res * old_res / 2);
            if (old_res == new_res) {
                EXPECT_EQ(chunk.water_edge_flux, flux);
            } else {
                for (std::size_t index = 0; index < chunk.water_bed_mm.size(); ++index) {
                    EXPECT_FLOAT_EQ(
                        chunk.water_level_data[index],
                        static_cast<float>(static_cast<std::int64_t>(chunk.water_bed_mm[index]) +
                                           chunk.water_depth_mm[index]) /
                            1000.0f);
                }
            }
            WorldStreamingState restored;
            std::vector<std::string> errors;
            ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(
                Persistence::SerializeWorldStreamingStateSnapshotJson(saved), restored, errors));
            ASSERT_TRUE(errors.empty());
            const auto loaded = restored.snapshot_chunks();
            ASSERT_EQ(loaded.size(), 1u);
            ASSERT_TRUE(loaded.front());
            EXPECT_EQ(loaded.front()->water_bed_mm, beds);
            EXPECT_EQ(loaded.front()->water_depth_mm, depths);
            SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
            WaterSystem water(nullptr, &world);
            water.SetSimResolution(new_res);
            world.SetWaterSystem(&water);
            ASSERT_TRUE(world.adopt_streamed_chunk(loaded.front()));
            const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{
                {loaded.front()->get_id(), loaded.front()}};
            EXPECT_EQ(water.MigrateChunksToSimResolution(chunks), old_res == new_res ? 0u : 1u);
            EXPECT_EQ(loaded.front()->water_bed_mm, chunk.water_bed_mm);
            EXPECT_EQ(loaded.front()->water_depth_mm, chunk.water_depth_mm);
            entt::basic_registry<> registry;
            for (int step = 0; step < 4; ++step) {
                water.update(registry, chunks);
                fixture.tick();
                EXPECT_EQ(loaded.front()->water_bed_mm, chunk.water_bed_mm);
                EXPECT_EQ(loaded.front()->water_depth_mm, chunk.water_depth_mm);
                EXPECT_EQ(loaded.front()->water_edge_flux, chunk.water_edge_flux);
            }
        }
    }
}

TEST(WaterSeedInputs,
     IntegerMigrationDoesNotRequireRenderMirrorsAndRefusesInvalidSourceResolution) {
    SeedFixture fixture;
    fixture.water().SetSimResolution(8);
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    for (std::size_t index = 0; index < chunk.water_bed_mm.size(); ++index) {
        chunk.water_bed_mm[index] = index % 2 == 0 ? std::numeric_limits<std::int32_t>::min()
                                                   : std::numeric_limits<std::int32_t>::max();
        chunk.water_depth_mm[index] = std::numeric_limits<std::int32_t>::max();
    }
    const auto beds = chunk.water_bed_mm;
    const auto depths = chunk.water_depth_mm;
    const int old_res = chunk.current_water_resolution.load();
    chunk.water_level_data.clear();
    chunk.water_flow_data.clear();
    fixture.water().SetSimResolution(16);
    EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
    EXPECT_EQ(chunk.water_bed_mm, MigratedWaterOracle(beds, old_res, 16));
    EXPECT_EQ(chunk.water_depth_mm, MigratedDepthOracle(depths, old_res, 16));
    const auto complete_beds = chunk.water_bed_mm;
    const auto complete_depths = chunk.water_depth_mm;
    fixture.water().SetSimResolution(8);
    for (const bool partial_bed : {false, true}) {
        if (partial_bed)
            chunk.water_bed_mm.pop_back();
        else
            chunk.water_depth_mm.pop_back();
        const auto partial_beds = chunk.water_bed_mm;
        const auto partial_depths = chunk.water_depth_mm;
        EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 0u);
        EXPECT_EQ(chunk.water_bed_mm, partial_beds);
        EXPECT_EQ(chunk.water_depth_mm, partial_depths);
        chunk.water_bed_mm = complete_beds;
        chunk.water_depth_mm = complete_depths;
    }
    for (const int invalid : {-1, 0, 1, 3, 33, std::numeric_limits<int>::max()}) {
        chunk.current_water_resolution.store(invalid);
        const auto before_beds = chunk.water_bed_mm;
        const auto before_depths = chunk.water_depth_mm;
        EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 0u);
        EXPECT_EQ(chunk.current_water_resolution.load(), invalid);
        EXPECT_EQ(chunk.water_bed_mm, before_beds);
        EXPECT_EQ(chunk.water_depth_mm, before_depths);
    }
}

void ExpectRefusedWaterMirrors(const Chunk& chunk,
                               const std::vector<float>& terrain,
                               const std::vector<float>& rest,
                               const std::vector<Vec2>& flow) {
    EXPECT_EQ(chunk.water_sim_terrain_height, terrain);
    EXPECT_EQ(chunk.water_rest_level, rest);
    EXPECT_EQ(chunk.water_flow_data, flow);
    EXPECT_TRUE(chunk.water_mesh_generated.load());
    EXPECT_EQ(chunk.water_mesh_dirty_ticks, 9);
}

void ExpectRejectedDisplacementIsInert(WaterSystem& water, Chunk& chunk, const Vec3& position) {
    const auto revision = chunk.water_revision();
    const auto authority_revision = chunk.authority_hash_revision();
    const bool pending = chunk.is_water_state_dirty();
    const bool save_dirty = chunk.is_voxel_data_dirty();
    water.apply_displacement(position, 1.0f);
    EXPECT_EQ(chunk.water_revision(), revision);
    EXPECT_EQ(chunk.authority_hash_revision(), authority_revision);
    EXPECT_EQ(chunk.is_water_state_dirty(), pending);
    EXPECT_EQ(chunk.is_voxel_data_dirty(), save_dirty);
    EXPECT_FALSE(chunk.has_water_authority());
}

TEST(WaterSeedInputs, RejectedAdjacentGridsNeverEnterSolverSeamsOrExternalEdits) {
    for (const int target : {8, 16}) {
        for (const std::size_t partial : {0u, 1u, 255u, 257u}) {
            for (const bool partial_bed : {false, true}) {
                SeedFixture fixture(2);
                fixture.tick();
                fixture.water().SetSimResolution(target);
                fixture.water().SetHydrology(true, 3, 1);
                entt::registry sources;
                for (const auto& [id, chunk] : fixture.chunks()) {
                    (void)id;
                    auto& malformed = partial_bed ? chunk->water_bed_mm : chunk->water_depth_mm;
                    malformed.resize(partial, 700);
                    chunk->is_water_sleeping.store(false);
                    chunk->ticks_below_threshold = 7;
                    chunk->water_mesh_generated.store(true);
                    chunk->water_mesh_dirty_ticks = 9;
                    const auto entity = sources.create();
                    sources.emplace<Components::TransformComponent>(entity).position =
                        Vec3(chunk->get_coords() * IVec3(CHUNK_SIZE_X, 0, CHUNK_SIZE_Z)) +
                        Vec3(8.0f, 0.0f, 8.0f);
                    sources.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate =
                        1.0f;
                    EXPECT_FALSE(fixture.water().ResizeSimulationGrid(
                        *chunk, static_cast<Systems::WaterDetailLevel>(target)));
                }
                EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 0u);
                std::unordered_map<ChunkID, std::vector<std::int32_t>> beds, depths, fluxes;
                std::unordered_map<ChunkID, std::vector<float>> levels, terrain, rest;
                std::unordered_map<ChunkID, std::vector<Vec2>> flows;
                for (const auto& [id, chunk] : fixture.chunks()) {
                    beds.emplace(id, chunk->water_bed_mm);
                    depths.emplace(id, chunk->water_depth_mm);
                    fluxes.emplace(id, chunk->water_edge_flux);
                    levels.emplace(id, chunk->water_level_data);
                    terrain.emplace(id, chunk->water_sim_terrain_height);
                    rest.emplace(id, chunk->water_rest_level);
                    flows.emplace(id, chunk->water_flow_data);
                }
                // Multiple ticks cover both rotating resize candidates and refusal retries.
                for (int tick = 0; tick < 3; ++tick) {
                    fixture.water().update(sources, fixture.chunks());
                    EXPECT_EQ(fixture.water().cells_stepped_last_update(), 0u);
                    EXPECT_EQ(fixture.water().dbg_awake_water_chunks(), 0u);
                    EXPECT_EQ(fixture.water().dbg_seam_wet_pairs(), 0);
                    for (const auto& [id, chunk] : fixture.chunks()) {
                        const Vec3 position =
                            Vec3(chunk->get_coords() * IVec3(CHUNK_SIZE_X, 0, CHUNK_SIZE_Z)) +
                            Vec3(8.0f, 0.0f, 8.0f);
                        EXPECT_FALSE(fixture.world().debug_water_grid_at(position.x, position.z));
                        ExpectRejectedDisplacementIsInert(fixture.water(), *chunk, position);
                        EXPECT_EQ(fixture.water().EditTerrainBed(position, -100, 4.0f), 0);
                        EXPECT_EQ(chunk->current_water_resolution.load(), 16);
                        EXPECT_EQ(chunk->water_bed_mm, beds.at(id));
                        EXPECT_EQ(chunk->water_depth_mm, depths.at(id));
                        EXPECT_EQ(chunk->water_edge_flux, fluxes.at(id));
                        EXPECT_EQ(chunk->water_level_data, levels.at(id));
                        ExpectRefusedWaterMirrors(
                            *chunk, terrain.at(id), rest.at(id), flows.at(id));
                        EXPECT_FALSE(chunk->is_water_sleeping.load());
                        EXPECT_EQ(chunk->ticks_below_threshold, 7);
                    }
                }
            }
        }
    }
}

void ApplyRuntimeWaterMutation(SeedFixture& fixture,
                               Chunk& chunk,
                               std::string_view mutation,
                               const Vec3& position,
                               std::uint64_t revision) {
    if (mutation == "displacement") {
        const auto depth = chunk.water_depth_mm;
        fixture.water().apply_displacement(position, 1.0f);
        EXPECT_NE(chunk.water_depth_mm, depth);
        EXPECT_TRUE(chunk.is_water_state_dirty());
        EXPECT_FALSE(chunk.has_water_authority());
        EXPECT_TRUE(chunk.is_voxel_data_dirty());
        EXPECT_EQ(chunk.sdf_provenance(), ChunkSdfProvenance::GeneratedCurrentParams);
        EXPECT_EQ(chunk.authority_hash_revision(), revision);
    } else if (mutation == "bed") {
        ASSERT_GT(fixture.water().EditTerrainBed(position, -100, 4.0f), 0);
    } else if (mutation == "rain") {
        fixture.water().SetHydrology(true, 10, 0);
        fixture.tick();
    } else if (mutation == "source") {
        entt::registry sources;
        const auto entity = sources.create();
        sources.emplace<Components::TransformComponent>(entity).position = position;
        sources.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 1.0f;
        fixture.water().update(sources, fixture.chunks());
    } else if (mutation == "flux") {
        chunk.water_edge_flux[0] = 57;
        chunk.is_water_sleeping.store(false);
        fixture.tick();
    } else {
        fixture.water().SetSimResolution(16);
        ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
    }
}

void ExpectOwnedBedEditInvalidatesAuthority(WaterSystem& water,
                                            Chunk& chunk,
                                            const Vec3& position,
                                            std::uint64_t seed_generation) {
    const auto owned_revision = chunk.authority_hash_revision();
    const auto owned_voxel_revision = chunk.voxel_revision();
    ASSERT_GT(water.EditTerrainBed(position, -1, 4.0f), 0);
    EXPECT_TRUE(chunk.is_water_state_dirty());
    EXPECT_TRUE(chunk.is_voxel_data_dirty());
    EXPECT_TRUE(chunk.has_water_authority());
    EXPECT_GT(chunk.authority_hash_revision(), owned_revision);
    EXPECT_EQ(chunk.voxel_revision(), owned_voxel_revision);
    EXPECT_EQ(chunk.water_seed_edit_generation(), seed_generation);
}

TEST(WaterSeedInputs, RuntimeMutationsEnterAuthoritySnapshotsAndRegionHashes) {
    for (const std::string_view mutation :
         {"displacement", "bed", "rain", "source", "flux", "resize"}) {
        SCOPED_TRACE(mutation);
        SeedFixture fixture;
        const auto chunk = fixture.chunks().begin()->second;
        chunk->set_state(ChunkState::Idle);
        chunk->mark_sdf_generated_current_params();
        chunk->is_water_sleeping.store(true);
        fixture.water().SetSimResolution(8);
        fixture.water().SetHydrology(true, 0, 0);
        fixture.tick();
        ASSERT_TRUE(chunk->has_water_sim.load());
        ASSERT_FALSE(chunk->has_water_authority());
        ASSERT_FALSE(chunk->is_voxel_data_dirty());
        ASSERT_EQ(chunk->current_water_resolution.load(), 8);
        ASSERT_EQ(chunk->water_bed_mm.size(), 64u);
        ASSERT_EQ(chunk->water_depth_mm.size(), 64u);
        ASSERT_EQ(chunk->water_edge_flux.size(), 128u);
        ASSERT_EQ(chunk->water_level_data.size(), 64u);
        ASSERT_EQ(chunk->water_flow_data.size(), 64u);
        ASSERT_EQ(chunk->water_sim_terrain_height.size(), 64u);
        ASSERT_EQ(chunk->water_rest_level.size(), 64u);
        chunk->water_bed_mm.assign(64, 4000);
        chunk->water_depth_mm.assign(64, 0);
        chunk->water_edge_flux.assign(128, 0);
        chunk->water_level_data.assign(64, 4.0f);
        chunk->water_sim_terrain_height.assign(64, 4.0f);
        const Vec3 position = Vec3(chunk->get_coords() * IVec3(CHUNK_SIZE_X, 0, CHUNK_SIZE_Z)) +
                              Vec3(8.0f, 0.0f, 8.0f);
        WorldStreamingState original;
        ASSERT_TRUE(original.insert_chunk(chunk));
        const auto empty_hash = Persistence::ComputeRegionContentHash(original);
        const auto revision = chunk->authority_hash_revision();
        const auto voxel_revision = chunk->voxel_revision();
        const auto seed_generation = chunk->water_seed_edit_generation();
        (void)fixture.water().get_water_level_at(position.x, position.z);
        (void)fixture.water().get_water_flow_at(position.x, position.z);
        EXPECT_EQ(chunk->authority_hash_revision(), revision);
        EXPECT_FALSE(chunk->has_water_authority());
        ApplyRuntimeWaterMutation(fixture, *chunk, mutation, position, revision);
        EXPECT_TRUE(chunk->is_water_state_dirty());
        EXPECT_FALSE(chunk->has_water_authority());
        EXPECT_EQ(chunk->authority_hash_revision(), revision);
        EXPECT_EQ(chunk->voxel_revision(), voxel_revision);
        fixture.world().sync_water_authority();
        EXPECT_TRUE(chunk->has_water_authority());
        EXPECT_TRUE(chunk->has_simulation_authority());
        EXPECT_FALSE(chunk->has_terrain_authority());
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_GT(chunk->authority_hash_revision(), revision);
        EXPECT_EQ(chunk->voxel_revision(), voxel_revision + 1u);
        EXPECT_EQ(chunk->water_seed_edit_generation(), seed_generation);
        Persistence::RegionContentHasher hasher;
        hasher.append(*chunk);
        EXPECT_FALSE(hasher.empty());
        const auto hash = Persistence::ComputeRegionContentHash(original);
        EXPECT_NE(hash, empty_hash);
        const auto snapshot = Persistence::SerializeChunkAuthoritySnapshotJson(*chunk);
        const auto record = nlohmann::json::parse(snapshot)["chunks"][0];
        EXPECT_EQ(record["authority"]["water_owned"], true);
        EXPECT_EQ(record["water_authority"], "generated");
        WorldStreamingState restored;
        std::vector<std::string> errors;
        ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(snapshot, restored, errors));
        ASSERT_TRUE(errors.empty());
        const auto loaded = restored.find_chunk(chunk->get_id());
        ASSERT_NE(loaded, nullptr);
        EXPECT_TRUE(loaded->has_water_authority());
        EXPECT_FALSE(loaded->has_terrain_authority());
        EXPECT_TRUE(loaded->same_water_state(*chunk));
        EXPECT_EQ(Persistence::ComputeRegionContentHash(restored), hash);
        chunk->clear_voxel_data_dirty();
        EXPECT_TRUE(chunk->has_water_authority());
        EXPECT_EQ(Persistence::ComputeRegionContentHash(original), hash);
        EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*chunk), snapshot);
        ExpectOwnedBedEditInvalidatesAuthority(fixture.water(), *chunk, position, seed_generation);
    }
}

TEST(WaterSeedInputs, SleepBookkeepingPersistsOnlyWithDurableWater) {
    for (const int resolution : {8, 16}) {
        for (const int calm_ticks :
             {0, 119, std::numeric_limits<int>::max() - 1, std::numeric_limits<int>::max()}) {
            for (const bool durable : {false, true}) {
                SCOPED_TRACE(resolution);
                SCOPED_TRACE(calm_ticks);
                SCOPED_TRACE(durable);
                SeedFixture fixture;
                auto& chunk = *fixture.chunks().begin()->second;
                chunk.set_state(ChunkState::Idle);
                chunk.mark_sdf_generated_current_params();
                chunk.is_water_sleeping.store(true);
                fixture.water().SetSimResolution(resolution);
                fixture.water().SetHydrology(true, 0, 0);
                fixture.tick(); // Pure initialization of an isolated sleeping chunk is regenerable.
                ASSERT_FALSE(chunk.needs_authority());
                if (durable) {
                    chunk.mark_water_state_dirty(); // An earlier real water change, already saved.
                    fixture.world().sync_water_authority();
                    ASSERT_TRUE(chunk.has_water_authority());
                    chunk.clear_voxel_data_dirty();
                }
                const auto cells =
                    static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
                chunk.water_bed_mm.assign(cells, 4000);
                chunk.water_depth_mm.assign(cells, 0);
                chunk.water_edge_flux.assign(2 * cells, 0);
                chunk.ticks_below_threshold = calm_ticks;
                chunk.is_water_sleeping.store(false);
                const auto revision = chunk.water_revision();
                fixture.tick();
                EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, 0));
                EXPECT_EQ(chunk.water_edge_flux, std::vector<std::int32_t>(2 * cells, 0));
                const int expected_ticks =
                    calm_ticks == std::numeric_limits<int>::max() ? calm_ticks : calm_ticks + 1;
                EXPECT_EQ(chunk.ticks_below_threshold, expected_ticks);
                EXPECT_EQ(chunk.is_water_sleeping.load(), calm_ticks >= 119);
                // Every case changes the counter or the sleep flag, but only durable water saves
                // it.
                EXPECT_EQ(chunk.is_water_state_dirty(), durable);
                EXPECT_EQ(chunk.water_revision() != revision, durable);
                fixture.world().sync_water_authority();
                EXPECT_EQ(chunk.has_water_authority(), durable);
                EXPECT_EQ(chunk.is_voxel_data_dirty(), durable);
                if (!durable) {
                    EXPECT_FALSE(chunk.needs_authority());
                    continue;
                }
                WorldStreamingState saved;
                ASSERT_TRUE(saved.insert_chunk(fixture.chunks().begin()->second));
                WorldStreamingState restored;
                std::vector<std::string> errors;
                ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(
                    Persistence::SerializeWorldStreamingStateSnapshotJson(saved),
                    restored,
                    errors));
                const auto loaded = restored.snapshot_chunks();
                ASSERT_EQ(loaded.size(), 1u);
                EXPECT_EQ(loaded.front()->ticks_below_threshold, chunk.ticks_below_threshold);
                EXPECT_EQ(loaded.front()->is_water_sleeping.load(), chunk.is_water_sleeping.load());
                EXPECT_TRUE(loaded.front()->needs_authority());
            }
        }
    }
}

TEST(WaterSeedInputs, NeighborWakeMarksOnlyDurableWater) {
    for (const bool durable : {false, true}) {
        SCOPED_TRACE(durable);
        SeedFixture fixture(2);
        fixture.water().SetSimResolution(8);
        fixture.water().SetHydrology(true, 0, 0);
        for (const auto& [id, chunk] : fixture.chunks()) {
            (void)id;
            chunk->mark_sdf_generated_current_params();
            chunk->is_water_sleeping.store(true);
        }
        fixture.tick();
        for (const auto& [id, chunk] : fixture.chunks()) {
            (void)id;
            ASSERT_FALSE(chunk->needs_authority());
            chunk->water_bed_mm.assign(64, 4000);
            chunk->water_depth_mm.assign(64, 0);
            chunk->water_edge_flux.assign(128, 0);
            chunk->is_water_sleeping.store(chunk->get_coords().x == -4);
        }
        const auto sleeping = fixture.world().find_streamed_chunk({-4, 0, -2});
        const auto awake = fixture.world().find_streamed_chunk({-3, 0, -2});
        ASSERT_TRUE(sleeping);
        ASSERT_TRUE(awake);
        if (durable) {
            sleeping->mark_water_state_dirty(); // An earlier real water change, already saved.
            fixture.world().sync_water_authority();
            ASSERT_TRUE(sleeping->has_water_authority());
            sleeping->clear_voxel_data_dirty();
        }
        const auto before = sleeping->water_revision();
        const auto awake_before = awake->water_revision();
        fixture.tick();
        EXPECT_FALSE(sleeping->is_water_sleeping.load());
        EXPECT_EQ(awake->ticks_below_threshold, 1);
        EXPECT_EQ(awake->water_revision(), awake_before);
        EXPECT_FALSE(awake->needs_authority());
        if (durable) {
            // Wake and subsequent bookkeeping are separate persisted mutations.
            EXPECT_GE(sleeping->water_revision(), before + 2u);
            EXPECT_TRUE(sleeping->is_water_state_dirty());
        } else {
            EXPECT_EQ(sleeping->water_revision(), before);
            EXPECT_FALSE(sleeping->needs_authority());
        }
    }
}

TEST(WaterSeedInputs, DrySlopeTentativeFlowLeavesPristineWaterClean) {
    constexpr int kResolution = 8;
    constexpr std::size_t kCells = std::size_t{kResolution} * kResolution;
    for (const bool wet : {false, true}) {
        SCOPED_TRACE(wet);
        SeedFixture fixture;
        auto& chunk = *fixture.chunks().begin()->second;
        chunk.set_state(ChunkState::Idle);
        chunk.mark_sdf_generated_current_params();
        chunk.is_water_sleeping.store(true);
        fixture.water().SetSimResolution(kResolution);
        fixture.water().SetHydrology(true, 0, 0);
        fixture.tick();
        ASSERT_FALSE(chunk.needs_authority());
        // Every internal +X edge faces a 1 m rise, so the pipe step proposes flow on each one and
        // the outflow clamp of the dry source cell must return it to zero.
        chunk.water_bed_mm.resize(kCells);
        for (std::size_t cell = 0; cell != kCells; ++cell)
            chunk.water_bed_mm[cell] =
                4000 + 1000 * static_cast<std::int32_t>(cell % std::size_t{kResolution});
        chunk.water_depth_mm.assign(kCells, 0);
        if (wet)
            chunk.water_depth_mm[kResolution - 1] = 500;
        chunk.water_edge_flux.assign(2 * kCells, 0);
        chunk.is_water_sleeping.store(false);
        const auto revision = chunk.water_revision();
        fixture.tick();
        if (!wet) {
            EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(kCells, 0));
            EXPECT_EQ(chunk.water_edge_flux, std::vector<std::int32_t>(2 * kCells, 0));
        } else {
            EXPECT_LT(chunk.water_depth_mm[kResolution - 1], 500);
        }
        EXPECT_EQ(chunk.is_water_state_dirty(), wet);
        EXPECT_EQ(chunk.water_revision() != revision, wet);
        fixture.world().sync_water_authority();
        EXPECT_EQ(chunk.has_water_authority(), wet);
        EXPECT_EQ(chunk.needs_authority(), wet);
    }
}

TEST(WaterSeedInputs, FluxOnlyChangesPersistWithoutDepthDelta) {
    for (const int resolution : {16, 2, 8, 4, 16}) {
        for (const int changed_edge : {-1, 0, 1, 2}) {
            SCOPED_TRACE(resolution);
            SCOPED_TRACE(changed_edge);
            SeedFixture fixture;
            auto& chunk = *fixture.chunks().begin()->second;
            chunk.set_state(ChunkState::Idle);
            chunk.mark_sdf_generated_current_params();
            chunk.is_water_sleeping.store(true);
            fixture.water().SetSimResolution(resolution);
            fixture.water().SetHydrology(true, 0, 0);
            fixture.tick();
            ASSERT_FALSE(chunk.needs_authority());
            const auto cells =
                static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
            chunk.water_bed_mm.assign(cells, 4000);
            chunk.water_depth_mm.assign(cells, 0);
            chunk.water_edge_flux.assign(2 * cells, 0);
            if (changed_edge == 0)
                chunk.water_edge_flux.front() = 57; // Internal momentum on a level dry bed.
            else if (changed_edge == 1)
                chunk.water_edge_flux.back() = 57; // Boundary momentum is cleared by the kernel.
            else if (changed_edge == 2)
                chunk.water_edge_flux.clear(); // Missing momentum is repaired before the step.
            chunk.ticks_below_threshold = 0;
            chunk.is_water_sleeping.store(false);
            const auto revision = chunk.water_revision();
            fixture.tick();
            EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, 0));
            EXPECT_EQ(chunk.water_edge_flux, std::vector<std::int32_t>(2 * cells, 0));
            EXPECT_EQ(chunk.max_water_delta_last_tick, 0.0f);
            EXPECT_EQ(chunk.ticks_below_threshold, 1);
            const bool changed = changed_edge >= 0;
            EXPECT_EQ(chunk.is_water_state_dirty(), changed);
            // A flux mutation also makes the subsequent calm-counter change durable.
            EXPECT_EQ(chunk.water_revision(), revision + (changed ? 2u : 0u));
            fixture.world().sync_water_authority();
            EXPECT_EQ(chunk.has_water_authority(), changed);
            EXPECT_EQ(chunk.is_voxel_data_dirty(), changed);
        }
    }
}

TEST(WaterSeedInputs, InvalidResolutionAndMissingIntegerArraysCannotWakeOrStep) {
    for (const int resolution : {0, 1, 3, 33, std::numeric_limits<int>::max()}) {
        SeedFixture fixture(2);
        fixture.tick();
        for (const auto& [id, chunk] : fixture.chunks()) {
            (void)id;
            chunk->current_water_resolution.store(resolution);
            chunk->is_water_sleeping.store(true);
        }
        fixture.water().SetHydrology(true, 3, 1);
        fixture.tick();
        EXPECT_EQ(fixture.water().cells_stepped_last_update(), 0u);
        for (const auto& [id, chunk] : fixture.chunks()) {
            (void)id;
            EXPECT_TRUE(chunk->is_water_sleeping.load());
        }
    }
    for (const int missing : {0, 1, 2}) {
        SeedFixture fixture(2);
        fixture.tick();
        auto& malformed = *fixture.chunks().begin()->second;
        if (missing == 0)
            malformed.water_bed_mm.clear();
        else if (missing == 1)
            malformed.water_depth_mm.clear();
        else {
            // Missing flux alone is valid: the solver initializes its momentum.
            // A missing pair member must still refuse even with missing flux.
            malformed.water_bed_mm.clear();
            malformed.water_edge_flux.clear();
        }
        malformed.is_water_sleeping.store(false);
        for (const auto& [id, chunk] : fixture.chunks()) {
            (void)id;
            if (chunk.get() != &malformed)
                chunk->is_water_sleeping.store(true);
        }
        fixture.tick();
        EXPECT_EQ(fixture.water().cells_stepped_last_update(), 0u);
        EXPECT_EQ(fixture.water().dbg_seam_wet_pairs(), 0);
        for (const auto& [id, chunk] : fixture.chunks()) {
            (void)id;
            if (chunk.get() != &malformed) {
                EXPECT_TRUE(chunk->is_water_sleeping.load());
            }
        }
    }
}

TEST(WaterSeedInputs, CompleteIntegerPairStepsWithAbsentOrWrongSizedFlux) {
    for (const std::size_t flux_size : {0u, 1u, 127u, 129u}) {
        SCOPED_TRACE(flux_size);
        SeedFixture adopted;
        SeedFixture reference;
        for (auto* fixture : {&adopted, &reference}) {
            fixture->water().SetSimResolution(8);
            fixture->water().SetHydrology(true, 3, 1);
            fixture->tick(); // Exercise normal chunk seeding before adoption.
            auto& chunk = *fixture->chunks().begin()->second;
            chunk.water_bed_mm.assign(64, 4000);
            chunk.water_depth_mm.assign(64, 2000);
            chunk.water_edge_flux.assign(128, 0);
            chunk.is_water_sleeping.store(false);
        }
        auto& chunk = *adopted.chunks().begin()->second;
        chunk.water_edge_flux.assign(flux_size, 700);
        const auto before = chunk.water_depth_mm;
        adopted.tick();
        reference.tick();
        EXPECT_EQ(adopted.water().cells_stepped_last_update(), 64u);
        EXPECT_NE(chunk.water_depth_mm, before);
        EXPECT_EQ(chunk.water_edge_flux.size(), 128u);
        ExpectSameWater(adopted, reference);
    }
}

TEST(WaterSeedInputs, CompletePairsWithoutFluxExchangeAcrossSeam) {
    SeedFixture fixture(2);
    fixture.water().SetSimResolution(8);
    fixture.water().SetHydrology(true, 0, 0);
    fixture.tick();
    for (const auto& [id, chunk] : fixture.chunks()) {
        (void)id;
        chunk->water_bed_mm.assign(64, 4000);
        chunk->water_depth_mm.assign(64, chunk->get_coords().x == -4 ? 2000 : 1000);
        chunk->water_edge_flux.clear();
        chunk->is_water_sleeping.store(false);
    }
    fixture.tick();
    EXPECT_EQ(fixture.water().cells_stepped_last_update(), 128u);
    EXPECT_GT(fixture.water().dbg_seam_wet_pairs(), 0);
    std::int64_t total_depth = 0;
    for (const auto& [id, chunk] : fixture.chunks()) {
        (void)id;
        EXPECT_EQ(chunk->water_edge_flux.size(), 128u);
        const auto original_depth = chunk->get_coords().x == -4 ? 2000 : 1000;
        EXPECT_NE(chunk->water_depth_mm, std::vector<std::int32_t>(64, original_depth));
        for (const auto depth : chunk->water_depth_mm)
            total_depth += depth;
    }
    EXPECT_EQ(total_depth, 64 * 3000);
}

TEST(WaterSeedInputs, SourceReadinessRequiresTheSameArraysAsInjection) {
    SeedFixture fixture;
    fixture.water().SetSimResolution(8);
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    const Vec3 position =
        Vec3(chunk.get_coords() * IVec3(CHUNK_SIZE_X, 0, CHUNK_SIZE_Z)) + Vec3(8.0f, 0.0f, 8.0f);
    const float terrain = fixture.world().GetTerrainHeightAt(position.x, position.z);
    const float expected_surface = terrain + 10.0f;
    ASSERT_NE(expected_surface, terrain); // Distinguish a live read from the terrain fallback.
    for (const int field : {0, 1, 2, 3, 4}) {
        for (const std::size_t length : {0u, 63u, 64u, 65u}) {
            SCOPED_TRACE(field);
            SCOPED_TRACE(length);
            chunk.water_bed_mm.assign(64, 4000);
            chunk.water_depth_mm.assign(64, 2000);
            chunk.water_level_data.assign(64, expected_surface);
            chunk.water_flow_data.assign(64, Vec2(0.0f));
            chunk.water_sim_terrain_height.assign(64, 4.0f);
            chunk.water_edge_flux.clear(); // Injection does not require momentum storage.
            if (field == 0)
                chunk.water_bed_mm.resize(length);
            else if (field == 1)
                chunk.water_depth_mm.resize(length);
            else if (field == 2)
                chunk.water_level_data.resize(length);
            else if (field == 3)
                chunk.water_flow_data.resize(length);
            else
                chunk.water_sim_terrain_height.resize(length);
            const bool ready = field < 2 ? length == 64u : length >= 64u;
            EXPECT_EQ(fixture.world().debug_water_grid_at(position.x, position.z), ready);
            if (ready) {
                EXPECT_FLOAT_EQ(fixture.world().live_water_surface_at(position.x, position.z),
                                expected_surface);
            }
        }
    }
    for (const int resolution : {0, 1, 3, 33, std::numeric_limits<int>::max()}) {
        chunk.current_water_resolution.store(resolution);
        EXPECT_FALSE(fixture.world().debug_water_grid_at(position.x, position.z));
    }
    chunk.current_water_resolution.store(8);
    chunk.has_water_sim.store(false);
    EXPECT_FALSE(fixture.world().debug_water_grid_at(position.x, position.z));
    EXPECT_FALSE(fixture.world().debug_water_grid_at(1000.0f, 1000.0f));
}

TEST(WaterSeedInputs, LegacyFloatPairMigratesTogetherAndThenSteps) {
    SeedFixture fixture;
    fixture.water().SetSimResolution(8);
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    chunk.water_bed_mm.clear();
    chunk.water_depth_mm.clear();
    chunk.water_edge_flux.clear();
    chunk.water_level_data.assign(64, 1000.0f);
    chunk.water_flow_data.assign(64, Vec2(0.0f));
    fixture.water().SetSimResolution(16);
    ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
    ASSERT_EQ(chunk.water_bed_mm.size(), 256u);
    ASSERT_EQ(chunk.water_depth_mm.size(), 256u);
    EXPECT_EQ(chunk.water_edge_flux.size(), 512u);
    for (std::size_t index = 0; index < 256; ++index) {
        // Legacy floats quantize bed and depth independently at mm precision.
        EXPECT_NEAR(chunk.water_level_data[index], 1000.0f, 0.002f);
        EXPECT_GT(chunk.water_depth_mm[index], 0);
    }
    fixture.water().SetHydrology(true, 3, 1);
    chunk.is_water_sleeping.store(false);
    const auto before = chunk.water_depth_mm;
    fixture.tick();
    EXPECT_EQ(fixture.water().cells_stepped_last_update(), 256u);
    EXPECT_NE(chunk.water_depth_mm, before);
}

TEST(WaterSeedInputs, SameResolutionLegacyFloatsMigrateAtLoadAndDirectResize) {
    for (const int resolution : {8, 16}) {
        for (const bool direct : {false, true}) {
            SeedFixture fixture;
            fixture.water().SetSimResolution(resolution);
            fixture.tick();
            auto& chunk = *fixture.chunks().begin()->second;
            const auto cells = static_cast<std::size_t>(resolution * resolution);
            chunk.water_bed_mm.clear();
            chunk.water_depth_mm.clear();
            chunk.water_edge_flux.clear();
            chunk.water_level_data.assign(cells, 1000.0f);
            chunk.water_flow_data.assign(cells, Vec2(2.0f, -3.0f));
            if (direct) {
                ASSERT_TRUE(fixture.water().ResizeSimulationGrid(
                    chunk, static_cast<Systems::WaterDetailLevel>(resolution)));
            } else {
                ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
            }
            ASSERT_EQ(chunk.water_bed_mm.size(), cells);
            ASSERT_EQ(chunk.water_depth_mm.size(), cells);
            EXPECT_EQ(chunk.water_edge_flux, std::vector<std::int32_t>(2 * cells, 0));
            for (std::size_t index = 0; index < cells; ++index) {
                EXPECT_NEAR(chunk.water_level_data[index], 1000.0f, 0.002f);
                EXPECT_GT(chunk.water_depth_mm[index], 0);
                EXPECT_EQ(chunk.water_flow_data[index], Vec2(2.0f, -3.0f));
            }
            const auto beds = chunk.water_bed_mm;
            const auto depths = chunk.water_depth_mm;
            ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 0u);
            EXPECT_EQ(chunk.water_bed_mm, beds);
            EXPECT_EQ(chunk.water_depth_mm, depths);
            fixture.water().SetHydrology(true, 3, 1);
            chunk.is_water_sleeping.store(false);
            fixture.tick();
            EXPECT_EQ(fixture.water().cells_stepped_last_update(), cells);
            EXPECT_NE(chunk.water_depth_mm, depths);
        }
    }
}

TEST(WaterSeedInputs, SameResolutionLegacyFloatsMigrateDuringLiveUpdate) {
    SeedFixture fixture;
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    const auto cells = chunk.water_level_data.size();
    chunk.water_bed_mm.clear();
    chunk.water_depth_mm.clear();
    chunk.water_edge_flux.clear();
    chunk.water_level_data.assign(cells, 1000.0f);
    chunk.water_flow_data.clear();
    chunk.is_water_sleeping.store(false);
    fixture.tick();
    EXPECT_EQ(chunk.water_bed_mm.size(), cells);
    EXPECT_EQ(chunk.water_depth_mm.size(), cells);
    EXPECT_EQ(fixture.water().cells_stepped_last_update(), cells);
}

TEST(WaterSeedInputs, SameResolutionIntegerAdoptionRebuildsMirrorsForQueriesAndSprings) {
    for (const int resolution : {8, 16}) {
        for (const bool direct : {false, true}) {
            SeedFixture fixture;
            fixture.water().SetSimResolution(resolution);
            fixture.water().SetHydrology(true, 0, 0);
            fixture.water().SetBootPaused(true);
            fixture.tick(); // Bind the query's resident set without advancing loaded water.
            auto& chunk = *fixture.chunks().begin()->second;
            const auto cells = static_cast<std::size_t>(resolution * resolution);
            chunk.has_water_sim.store(true);
            chunk.current_water_resolution.store(resolution);
            chunk.water_bed_mm.assign(cells, 100000);
            chunk.water_depth_mm.assign(cells, 1250);
            chunk.water_edge_flux.assign(2 * cells, 0);
            chunk.is_water_sleeping.store(true);
            chunk.water_mesh_generated.store(true);
            chunk.water_mesh_dirty_ticks = 9;
            const auto stamp = chunk.authority_stamp();
            const auto revision = chunk.water_revision();
            const auto hash = fixture.world().debug_water_state_hash().hash;
            if (direct) {
                ASSERT_TRUE(fixture.water().ResizeSimulationGrid(
                    chunk, static_cast<Systems::WaterDetailLevel>(resolution)));
            } else {
                // Mirror-only repair does not count as a resolution migration.
                EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 0u);
            }
            EXPECT_EQ(chunk.water_level_data, std::vector<float>(cells, 101.25f));
            EXPECT_EQ(chunk.water_sim_terrain_height, std::vector<float>(cells, 100.0f));
            EXPECT_EQ(chunk.water_flow_data, std::vector<Vec2>(cells, Vec2(0.0f)));
            EXPECT_FALSE(chunk.water_mesh_generated.load());
            EXPECT_EQ(chunk.water_mesh_dirty_ticks, 0);
            EXPECT_TRUE(fixture.water().mesh_invalidations().contains(chunk.get_id()));
            EXPECT_EQ(chunk.authority_stamp(), stamp);
            EXPECT_EQ(chunk.water_revision(), revision);
            EXPECT_FALSE(chunk.is_water_state_dirty());
            EXPECT_FALSE(chunk.is_voxel_data_dirty());
            EXPECT_FALSE(chunk.has_water_authority());
            EXPECT_TRUE(chunk.is_water_sleeping.load());
            EXPECT_EQ(fixture.world().debug_water_state_hash().hash, hash);
            EXPECT_EQ(chunk.water_bed_mm, std::vector<std::int32_t>(cells, 100000));
            EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(cells, 1250));
            EXPECT_EQ(chunk.water_edge_flux, std::vector<std::int32_t>(2 * cells, 0));

            const auto base = Vec3(chunk.get_coords() * IVec3(16, 0, 16));
            const auto position = base + Vec3(7.0f, 0.0f, 7.0f);
            EXPECT_FLOAT_EQ(fixture.water().get_water_level_at(position.x, position.z) - 100.0f,
                            1.25f);
            entt::registry sources;
            const auto spring = sources.create();
            sources.emplace<Components::TransformComponent>(spring).position = position;
            sources.emplace<Components::FlowingWaterSourceComponent>(spring).flow_rate = 1000.0f;
            fixture.water().SetBootPaused(false);
            fixture.water().update(sources, fixture.chunks());
            const auto spring_axis = 7 * resolution / CHUNK_SIZE_X;
            const auto spring_cell =
                static_cast<std::size_t>(spring_axis * resolution + spring_axis);
            EXPECT_GT(fixture.water().debug_source_injected_mm(), 0);
            EXPECT_GT(chunk.water_depth_mm[spring_cell], 1250);
        }
    }
}

TEST(WaterSeedInputs, IntegerMirrorRepairPreservesSizedMirrorsAndWellFormedSavedBytes) {
    for (const bool direct : {false, true}) {
        for (const int field : {0, 1, 2}) {
            for (const std::size_t length : {0u, 63u, 64u, 65u}) {
                SeedFixture fixture;
                fixture.water().SetSimResolution(8);
                fixture.tick();
                auto& chunk = *fixture.chunks().begin()->second;
                chunk.water_bed_mm.assign(64, std::numeric_limits<std::int32_t>::max());
                chunk.water_depth_mm.assign(64, std::numeric_limits<std::int32_t>::max());
                chunk.water_level_data.assign(field == 0 ? length : 64u, 12.0f);
                chunk.water_sim_terrain_height.assign(field == 1 ? length : 64u, 34.0f);
                chunk.water_flow_data.assign(field == 2 ? length : 64u, Vec2(2.0f, -3.0f));
                chunk.mark_water_data_dirty();
                const auto stamp = chunk.authority_stamp();
                const auto revision = chunk.water_revision();
                const auto hash = fixture.world().debug_water_state_hash().hash;
                chunk.water_mesh_generated.store(true);
                chunk.water_mesh_dirty_ticks = 9;
                fixture.water().acknowledge_mesh_invalidation(chunk.get_id());
                WorldStreamingState saved;
                ASSERT_TRUE(saved.insert_chunk(fixture.chunks().begin()->second));
                const auto bytes = Persistence::SerializeWorldStreamingStateSnapshotJson(saved);
                if (direct) {
                    ASSERT_TRUE(fixture.water().ResizeSimulationGrid(
                        chunk, Systems::WaterDetailLevel::Medium));
                } else {
                    EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 0u);
                }
                const bool repaired = length != 64u;
                const float surface =
                    static_cast<float>(std::int64_t{2} * std::numeric_limits<std::int32_t>::max()) /
                    1000.0f;
                const float bed =
                    static_cast<float>(std::numeric_limits<std::int32_t>::max()) / 1000.0f;
                EXPECT_EQ(chunk.water_level_data,
                          std::vector<float>(64, repaired && field == 0 ? surface : 12.0f));
                EXPECT_EQ(chunk.water_sim_terrain_height,
                          std::vector<float>(64, repaired && field == 1 ? bed : 34.0f));
                EXPECT_EQ(
                    chunk.water_flow_data,
                    std::vector<Vec2>(64, repaired && field == 2 ? Vec2(0.0f) : Vec2(2.0f, -3.0f)));
                EXPECT_EQ(chunk.authority_stamp(), stamp);
                EXPECT_EQ(chunk.water_revision(), revision);
                EXPECT_EQ(fixture.world().debug_water_state_hash().hash, hash);
                EXPECT_EQ(chunk.water_mesh_generated.load(), !repaired);
                EXPECT_EQ(chunk.water_mesh_dirty_ticks, repaired ? 0 : 9);
                EXPECT_EQ(fixture.water().mesh_invalidations().contains(chunk.get_id()), repaired);
                if (!repaired) {
                    EXPECT_EQ(Persistence::SerializeWorldStreamingStateSnapshotJson(saved), bytes);
                }
            }
        }
    }
}

TEST(WaterSeedInputs, IntegerMirrorRepairRefusesPartialAuthorityAndChunksWithoutSimulation) {
    for (const bool direct : {false, true}) {
        for (const bool has_sim : {false, true}) {
            for (const bool partial_bed : {false, true}) {
                for (const std::size_t length : {0u, 63u, 64u, 65u}) {
                    if (has_sim && length == 64u) {
                        continue;
                    }
                    SeedFixture fixture;
                    fixture.water().SetSimResolution(8);
                    auto& chunk = *fixture.chunks().begin()->second;
                    chunk.current_water_resolution.store(8);
                    chunk.has_water_sim.store(has_sim);
                    chunk.water_bed_mm.assign(partial_bed ? length : 64u, 100000);
                    chunk.water_depth_mm.assign(partial_bed ? 64u : length, 1250);
                    chunk.water_mesh_generated.store(true);
                    const auto beds = chunk.water_bed_mm;
                    const auto depths = chunk.water_depth_mm;
                    const auto stamp = chunk.authority_stamp();
                    if (direct) {
                        EXPECT_FALSE(fixture.water().ResizeSimulationGrid(
                            chunk, Systems::WaterDetailLevel::Medium));
                    } else {
                        EXPECT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()),
                                  0u);
                    }
                    EXPECT_TRUE(chunk.water_level_data.empty());
                    EXPECT_TRUE(chunk.water_sim_terrain_height.empty());
                    EXPECT_TRUE(chunk.water_flow_data.empty());
                    EXPECT_TRUE(chunk.water_mesh_generated.load());
                    EXPECT_TRUE(fixture.water().mesh_invalidations().empty());
                    EXPECT_EQ(chunk.water_bed_mm, beds);
                    EXPECT_EQ(chunk.water_depth_mm, depths);
                    EXPECT_EQ(chunk.authority_stamp(), stamp);
                    EXPECT_EQ(chunk.has_water_sim.load(), has_sim);
                }
            }
        }
    }
}

TEST(WaterSeedInputs, LegacyMissingOrShortSurfaceKeepsAvailableFlow) {
    for (const std::size_t surface_cells : {0u, 3u}) {
        for (const std::size_t flow_cells : {0u, 4u}) {
            SeedFixture fixture;
            fixture.water().SetSimResolution(8);
            fixture.tick();
            auto& chunk = *fixture.chunks().begin()->second;
            chunk.current_water_resolution.store(2);
            chunk.water_bed_mm.clear();
            chunk.water_depth_mm.clear();
            chunk.water_edge_flux.clear();
            chunk.water_level_data.assign(surface_cells, 1000.0f);
            chunk.water_flow_data.assign(flow_cells, Vec2(2.0f, -3.0f));
            ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
            ASSERT_EQ(chunk.water_depth_mm.size(), 64u);
            ASSERT_EQ(chunk.water_flow_data.size(), 64u);
            for (std::size_t index = 0; index < 64; ++index) {
                const float terrain = chunk.water_sim_terrain_height[index];
                const auto depth = std::max(0L, std::lround((SEA_LEVEL - terrain) * 1000.0f));
                EXPECT_EQ(chunk.water_depth_mm[index], depth);
                EXPECT_EQ(chunk.water_flow_data[index],
                          flow_cells == 0 ? Vec2(0.0f) : Vec2(2.0f, -3.0f));
            }
        }
    }
}

TEST(WaterSeedInputs, LegacySurfaceMigrationDefaultsOnlyMissingFlowSamples) {
    for (const int old_res : {2, 8, 16, 32}) {
        for (const int new_res : {8, 16}) {
            const auto old_cells = static_cast<std::size_t>(old_res * old_res);
            for (const auto flow_cells :
                 {std::size_t{0}, std::size_t{1}, old_cells - 1, old_cells}) {
                SeedFixture fixture;
                fixture.water().SetSimResolution(new_res);
                fixture.tick();
                auto& chunk = *fixture.chunks().begin()->second;
                chunk.current_water_resolution.store(old_res);
                chunk.water_bed_mm.clear();
                chunk.water_depth_mm.clear();
                chunk.water_edge_flux.clear();
                chunk.water_level_data.resize(old_cells);
                for (int z = 0; z < old_res; ++z)
                    for (int x = 0; x < old_res; ++x)
                        chunk.water_level_data[static_cast<std::size_t>(z * old_res + x)] =
                            1000.0f + static_cast<float>(64 * z + x);
                chunk.water_flow_data.assign(flow_cells, Vec2(2.0f, -3.0f));
                ASSERT_EQ(fixture.water().MigrateChunksToSimResolution(fixture.chunks()), 1u);
                ASSERT_EQ(chunk.water_level_data.size(),
                          static_cast<std::size_t>(new_res * new_res));
                ASSERT_EQ(chunk.water_flow_data.size(), chunk.water_level_data.size());
                for (int z = 0; z < new_res; ++z) {
                    for (int x = 0; x < new_res; ++x) {
                        const double sx = static_cast<double>(x * (old_res - 1)) / (new_res - 1);
                        const double sz = static_cast<double>(z * (old_res - 1)) / (new_res - 1);
                        const int x0 = static_cast<int>(sx);
                        const int z0 = static_cast<int>(sz);
                        const double fx = sx - x0;
                        const double fz = sz - z0;
                        const auto available = [&](int ix, int iz) {
                            return static_cast<std::size_t>(iz * old_res + ix) < flow_cells ? 1.0
                                                                                            : 0.0;
                        };
                        const int x1 = std::min(x0 + 1, old_res - 1);
                        const int z1 = std::min(z0 + 1, old_res - 1);
                        const double weight = (1 - fx) * (1 - fz) * available(x0, z0) +
                                              fx * (1 - fz) * available(x1, z0) +
                                              (1 - fx) * fz * available(x0, z1) +
                                              fx * fz * available(x1, z1);
                        const auto index = static_cast<std::size_t>(z * new_res + x);
                        EXPECT_NEAR(chunk.water_level_data[index], 1000.0 + sx + 64 * sz, 0.003);
                        EXPECT_GT(chunk.water_depth_mm[index], 0);
                        EXPECT_NEAR(chunk.water_flow_data[index].x, 2 * weight, 0.00001);
                        EXPECT_NEAR(chunk.water_flow_data[index].y, -3 * weight, 0.00001);
                    }
                }
            }
        }
    }
}

TEST(WaterSeedInputs, WorldWaterProbesRefuseUnsupportedResolutionBeforeSizeArithmetic) {
    SeedFixture fixture;
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    const auto coords = chunk.get_coords();
    const float x = static_cast<float>(coords.x * CHUNK_SIZE_X) + 8.0f;
    const float z = static_cast<float>(coords.z * CHUNK_SIZE_Z) + 8.0f;
    // A complete-looking 33x33 mirror is still outside the saved-grid contract.
    chunk.current_water_resolution.store(33);
    chunk.water_level_data.assign(33u * 33u, 10000.0f);
    EXPECT_FALSE(fixture.world().debug_water_grid_at(x, z));
    EXPECT_EQ(fixture.world().live_water_surface_at(x, z),
              fixture.world().GetTerrainHeightAt(x, z));
    // Extreme saved resolutions must refuse before res*res can overflow int.
    chunk.current_water_resolution.store(std::numeric_limits<int>::max());
    EXPECT_FALSE(fixture.world().debug_water_grid_at(x, z));
    EXPECT_EQ(fixture.world().live_water_surface_at(x, z),
              fixture.world().GetTerrainHeightAt(x, z));
}

TEST(WaterSeedInputs, NotReadyFallbackAndLateCompletionAreIdentical) {
    SeedFixture pending;
    SeedFixture ready;
    auto& pending_chunk = *pending.chunks().begin()->second;
    pending.prepare(pending_chunk, false);
    const auto late = pending_chunk.take_water_seed_inputs();
    pending_chunk.stage_water_seed_inputs(late);
    ready.prepare(*ready.chunks().begin()->second);
    const WaterAttribution::FrameScope attribution(true);
    pending.tick();
    ready.tick();
    EXPECT_EQ(attribution.snapshot().fallback_columns, 1u);
    EXPECT_EQ(attribution.snapshot().precomputed_columns, 1u);
    EXPECT_EQ(pending.water().dbg_seed_attribution().fallback_columns, 1u);
    EXPECT_EQ(ready.water().dbg_seed_attribution().precomputed_columns, 1u);
    EXPECT_FALSE(pending_chunk.water_seed_inputs());
    ExpectSameWater(pending, ready);
    ComputeHighWaterSeedInputs(*late, pending_chunk.get_coords(), pending.world());
    pending.tick();
    ready.tick();
    EXPECT_FALSE(pending_chunk.water_seed_inputs());
    EXPECT_EQ(pending.water().dbg_seed_attribution().fallback_columns, 0u);
    ExpectSameWater(pending, ready);
}

TEST(WaterSeedInputs, MixedReadinessPreservesHashedStateAndInitializationOrder) {
    SeedFixture prepared(13);
    SeedFixture fallback(13);
    SeedFixture mixed(13);
    std::vector<ChunkID> original_order;
    original_order.reserve(prepared.chunks().size());
    for (const auto& [id, chunk] : prepared.chunks()) {
        (void)chunk;
        original_order.push_back(id);
    }
    std::sort(original_order.begin(), original_order.end());
    for (std::size_t index = 0; index < original_order.size(); ++index) {
        const ChunkID id = original_order[index];
        auto& chunk = *prepared.chunks().at(id);
        auto& other = *mixed.chunks().at(id);
        // Exercise the edited-terrain path in the same hash comparison.
        chunk.mark_voxel_data_dirty();
        fallback.chunks().at(id)->mark_voxel_data_dirty();
        other.mark_voxel_data_dirty();
        prepared.prepare(chunk);
        mixed.prepare(other, index % 2 == 0);
    }
    for (std::size_t tick = 0; tick < 4; ++tick) {
        prepared.tick();
        fallback.tick();
        mixed.tick();
        const auto initialized = std::min((tick + 1) * 6, original_order.size());
        for (std::size_t i = 0; i < original_order.size(); ++i) {
            EXPECT_EQ(prepared.chunks().at(original_order[i])->has_water_sim.load(),
                      i < initialized);
        }
        EXPECT_EQ(prepared.world().debug_water_state_hash().water_chunks, initialized);
        ExpectSameWater(prepared, fallback);
        ExpectSameWater(prepared, mixed);
        if (tick < 2) {
            EXPECT_EQ(prepared.water().dbg_seed_attribution().precomputed_columns, 6u);
            EXPECT_EQ(fallback.water().dbg_seed_attribution().fallback_columns, 6u);
            EXPECT_EQ(mixed.water().dbg_seed_attribution().precomputed_columns, 3u);
            EXPECT_EQ(mixed.water().dbg_seed_attribution().fallback_columns, 3u);
        }
    }
    // Subsequent real water-bed edits also preserve the three hash trajectories.
    const Vec3 edit(-48.0f, 0.0f, -24.0f);
    EXPECT_GT(prepared.water().EditTerrainBed(edit, -4000, 8.0f), 0);
    fallback.water().EditTerrainBed(edit, -4000, 8.0f);
    mixed.water().EditTerrainBed(edit, -4000, 8.0f);
    prepared.tick();
    fallback.tick();
    mixed.tick();
    ExpectSameWater(prepared, fallback);
    ExpectSameWater(prepared, mixed);
}

TEST(WaterSeedInputs, ExistingGenerationWorkersPrepareBeforeActivation) {
    JobSystem jobs;
    jobs.startup(1);
    {
        SHIELD_WorldSystem world(&jobs, nullptr, SeedParams(), 777);
        WaterSystem water(&jobs, &world);
        world.SetWaterSystem(&water);
        const IVec3 coords(-4, 0, -2);
        world.dispatch_generation_jobs(std::vector<IVec3>{coords});
        world.wait_for_streaming_jobs();
        const auto chunk = world.find_streamed_chunk(coords);
        ASSERT_TRUE(chunk);
        ASSERT_TRUE(chunk->water_seed_inputs());
        ASSERT_TRUE(chunk->water_seed_inputs()->ready.load(std::memory_order_acquire));
        EXPECT_FALSE(chunk->has_water_sim.load());
        entt::basic_registry<> registry;
        const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{{chunk->get_id(), chunk}};
        water.update(registry, chunks);
        EXPECT_TRUE(chunk->has_water_sim.load());
        EXPECT_EQ(water.dbg_seed_attribution().precomputed_columns, 1u);
        EXPECT_EQ(water.dbg_seed_attribution().fallback_columns, 0u);
        SeedFixture inline_path;
        inline_path.tick();
        const auto& inline_chunk = *inline_path.chunks().begin()->second;
        EXPECT_EQ(world.debug_water_state_hash().hash,
                  inline_path.world().debug_water_state_hash().hash);
        ASSERT_EQ(chunk->water_rest_level.size(), inline_chunk.water_rest_level.size());
        ASSERT_EQ(chunk->water_sim_terrain_height.size(),
                  inline_chunk.water_sim_terrain_height.size());
        for (std::size_t cell = 0; cell < chunk->water_rest_level.size(); ++cell) {
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk->water_rest_level[cell]),
                      std::bit_cast<std::uint32_t>(inline_chunk.water_rest_level[cell]));
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk->water_sim_terrain_height[cell]),
                      std::bit_cast<std::uint32_t>(inline_chunk.water_sim_terrain_height[cell]));
        }
    }
    jobs.shutdown();
}

void ExpectPreparedConsumption(SHIELD_WorldSystem& world,
                               WaterSystem& water,
                               const std::shared_ptr<Chunk>& chunk,
                               bool deterministic_authority = false) {
    ASSERT_NE(chunk, nullptr);
    const auto* inputs = chunk->water_seed_inputs();
    ASSERT_NE(inputs, nullptr);
    ASSERT_TRUE(inputs->ready_for(16));
    EXPECT_EQ(inputs->generation,
              (WaterSeedGeneration{world.water_seed_terrain_generation(),
                                   chunk->water_seed_edit_generation()}));
    const auto coords = chunk->get_coords();
    // Independent fallback arithmetic and scalar query order, including hydro seams.
    {
        const auto scope = world.acquire_worldgen_sample_scope();
        for (int z = 0; z < 16; ++z) {
            for (int x = 0; x < 16; ++x) {
                const float wx = static_cast<float>(coords.x * CHUNK_SIZE_X) +
                                 (static_cast<float>(x) + 0.5f) * (CHUNK_SIZE_X / 16.0f);
                const float wz = static_cast<float>(coords.z * CHUNK_SIZE_Z) +
                                 (static_cast<float>(z) + 0.5f) * (CHUNK_SIZE_Z / 16.0f);
                const auto cell = static_cast<std::size_t>(z * 16 + x);
                EXPECT_EQ(std::bit_cast<std::uint32_t>(inputs->rest[cell]),
                          std::bit_cast<std::uint32_t>(world.WaterLevelAt(wx, wz)));
                EXPECT_EQ(std::bit_cast<std::uint32_t>(inputs->terrain[cell]),
                          std::bit_cast<std::uint32_t>(world.GetTerrainHeightAt(wx, wz)));
            }
        }
    }
    chunk->is_water_sleeping.store(true);
    WorldStreamingState saved, restored;
    ASSERT_TRUE(saved.insert_chunk(chunk));
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(
        Persistence::SerializeWorldStreamingStateSnapshotJson(saved, true), restored, errors));
    ASSERT_TRUE(errors.empty());
    const auto reference = restored.find_chunk(coords);
    ASSERT_NE(reference, nullptr);
    SHIELD_WorldSystem inline_world(nullptr, nullptr, world.get_params(), world.get_seed());
    WaterSystem inline_water(nullptr, &inline_world);
    ASSERT_TRUE(inline_world.adopt_streamed_chunk(reference));
    ASSERT_FALSE(reference->water_seed_inputs());
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> prepared_chunks{
        {chunk->get_id(), chunk}};
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> inline_chunks{
        {reference->get_id(), reference}};
    entt::registry registry;
    for (int tick = 0; tick < 3; ++tick) {
        water.update(registry, prepared_chunks, deterministic_authority);
        inline_water.update(registry, inline_chunks, deterministic_authority);
        if (tick == 0) {
            EXPECT_EQ(water.dbg_seed_attribution().precomputed_columns, 1u);
            EXPECT_EQ(water.dbg_seed_attribution().fallback_columns, 0u);
            EXPECT_EQ(water.dbg_seed_attribution().stale_columns, 0u);
            EXPECT_EQ(inline_water.dbg_seed_attribution().fallback_columns, 1u);
        }
        EXPECT_TRUE(chunk->same_water_state(*reference));
        EXPECT_EQ(world.debug_water_state_hash().hash, inline_world.debug_water_state_hash().hash);
        EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*chunk),
                  Persistence::SerializeChunkRecordPayloadJson(*reference));
        ASSERT_EQ(chunk->water_rest_level.size(), reference->water_rest_level.size());
        for (std::size_t cell = 0; cell < chunk->water_rest_level.size(); ++cell) {
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk->water_rest_level[cell]),
                      std::bit_cast<std::uint32_t>(reference->water_rest_level[cell]));
            EXPECT_EQ(std::bit_cast<std::uint32_t>(chunk->water_sim_terrain_height[cell]),
                      std::bit_cast<std::uint32_t>(reference->water_sim_terrain_height[cell]));
        }
    }
}

TEST(WaterSeedInputs, ExistingMeshWorkersPrepareEditRestoreCrossingAndGenerationKeys) {
    JobSystem jobs;
    jobs.startup(2);
    // Five event paths, both execution backends and both terrain consumers.
    // Each fixture admits one mesh candidate; generation and publication counts stay fixed.
    for (const bool workers : {false, true}) {
        for (const bool authority : {false, true}) {
            for (int path = 0; path < 5; ++path) {
                SCOPED_TRACE(::testing::Message() << workers << ',' << authority << ',' << path);
                auto params = SeedParams();
                params.base_amplitude = 0.0f;
                params.caves_enabled = false;
                SHIELD_WorldSystem world(workers ? &jobs : nullptr, nullptr, params, 777);
                WaterSystem water(workers ? &jobs : nullptr, &world);
                world.SetWaterSystem(&water);
                world.debug_set_streaming_radius_cap(1);
                const IVec3 coords(-4, 0, -2);
                world.dispatch_generation_jobs(std::vector<IVec3>{coords});
                world.wait_for_streaming_jobs();
                auto chunk = world.find_streamed_chunk(coords);
                ASSERT_NE(chunk, nullptr);
                ASSERT_NE(chunk->water_seed_inputs(), nullptr);
                if (path == 0) {
                    ASSERT_EQ(
                        world.EditTerrainVoxel(Vec3(-56.0f, 8.0f, -24.0f), 2.0f, true, nullptr), 1);
                } else if (path == 1) {
                    WorldStreamingState saved, restored;
                    ASSERT_TRUE(saved.insert_chunk(chunk));
                    const auto bytes =
                        Persistence::SerializeWorldStreamingStateSnapshotJson(saved, true);
                    world.clear_world(nullptr);
                    std::vector<std::string> errors;
                    ASSERT_TRUE(
                        Persistence::LoadWorldStreamingStateSnapshotJson(bytes, restored, errors));
                    ASSERT_TRUE(errors.empty());
                    chunk = restored.find_chunk(coords);
                    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
                    ASSERT_FALSE(chunk->water_seed_inputs());
                } else if (path == 2) {
                    // Cross the committed-region seam to a parked, unseeded column.
                    world.clear_world(nullptr);
                    world.set_durable_residency(true);
                    chunk = world.resolve_water_column(
                        {Persistence::WorldSaveService::kRegionChunkSpan, 0, -2});
                    ASSERT_NE(chunk, nullptr);
                    ASSERT_TRUE(world.unpark_chunk(chunk->get_id()));
                    ASSERT_FALSE(chunk->water_seed_inputs());
                } else if (path == 3) {
                    world.set_seed(778);
                } else {
                    params.height_offset += 5.0f;
                    world.set_params(params);
                }
                // Empty anchors exercise only the resident candidate: no fresh generation
                // can accidentally prepare it in place of the meshing worker under test.
                entt::registry registry;
                world.update(registry, std::vector<Vec3>{}, nullptr, false);
                EXPECT_EQ(world.get_last_streaming_budget_stats().scheduled_meshing, 1u);
                EXPECT_EQ(world.get_last_streaming_budget_stats().scheduled_generation, 0u);
                world.wait_for_streaming_jobs();
                ASSERT_NO_FATAL_FAILURE(ExpectPreparedConsumption(world, water, chunk, authority));
            }
        }
    }
}

TEST(WaterSeedInputs, ExistingCommittedReadWorkerPreparesColdRestoreAndHydroCrossing) {
    JobSystem jobs;
    jobs.startup(1);
    auto params = SeedParams();
    params.hydro_enabled = true;
    params.hydro_iterations = 1;
    SHIELD_WorldSystem world(&jobs, nullptr, params, 777);
    WaterSystem water(&jobs, &world);
    world.SetWaterSystem(&water);
    world.set_durable_residency(true);
    // Both sides of the negative/positive hydro and committed-region seams.
    for (const int x : {-1, 0, Persistence::WorldSaveService::kRegionChunkSpan}) {
        const IVec3 coords(x, 0, -1);
        auto saved = std::make_shared<Chunk>(coords);
        world.GenerateChunkData(*saved);
        saved->mark_sdf_loaded_or_edited();
        saved->normalize_for_park();
        const auto bytes = Persistence::SerializeChunkRecordPayloadJson(*saved);
        // Foreign data with coincident numeric keys must never suppress preparation.
        auto foreign = std::make_shared<HighWaterSeedInputs>();
        foreign->generation = {world.water_seed_terrain_generation(),
                               saved->water_seed_edit_generation()};
        foreign->terrain.fill(10000.0f);
        foreign->resolution = 16;
        foreign->ready.store(true, std::memory_order_release);
        saved->stage_water_seed_inputs(std::move(foreign));
        world.remember_durable_chunks({coords});
        std::atomic<unsigned> reads{0};
        std::atomic<bool> off_owner{false};
        world.set_durable_chunk_loader(
            [&](const IVec3& requested) {
                EXPECT_EQ(requested, coords);
                ++reads;
                off_owner.store(jobs.io_executor().is_current_worker(), std::memory_order_release);
                return saved;
            },
            {});
        ASSERT_TRUE(world.restore_authoritative_chunk(coords));
        ASSERT_FALSE(world.durable_read_failed());
        EXPECT_EQ(reads.load(), 1u);
        EXPECT_TRUE(off_owner.load(std::memory_order_acquire));
        EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*saved), bytes);
        ASSERT_NO_FATAL_FAILURE(ExpectPreparedConsumption(world, water, saved));
        world.clear_world(nullptr);
    }
}

TEST(WaterSeedInputs, MeshPreparationRetainsReadyInputsAndReplacesInvalidRequests) {
    JobSystem jobs;
    jobs.startup(1);
    for (int payload = 0; payload < 5; ++payload) {
        SCOPED_TRACE(payload);
        SHIELD_WorldSystem world(&jobs, nullptr, SeedParams(), 777);
        WaterSystem water(&jobs, &world);
        world.SetWaterSystem(&water);
        auto chunk = std::make_shared<Chunk>(IVec3(-4, 0, -2));
        world.GenerateChunkData(*chunk);
        chunk->set_state(ChunkState::Idle);
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        auto previous = std::make_shared<HighWaterSeedInputs>();
        previous->generation = {world.water_seed_terrain_generation(),
                                chunk->water_seed_edit_generation()};
        if (payload == 0 || payload >= 3) {
            const auto scope = world.acquire_worldgen_sample_scope();
            ComputeHighWaterSeedInputs(*previous, chunk->get_coords(), world);
        } else if (payload == 2) {
            previous->resolution = 8;
            previous->ready.store(true, std::memory_order_release);
        }
        if (payload == 3)
            ++previous->generation.terrain;
        if (payload == 4)
            ++previous->generation.edit;
        chunk->stage_water_seed_inputs(previous);
        entt::registry registry;
        world.update(registry, std::vector<Vec3>{}, nullptr, false);
        world.wait_for_streaming_jobs();
        EXPECT_EQ(chunk->water_seed_inputs() == previous.get(), payload == 0);
        ASSERT_NO_FATAL_FAILURE(ExpectPreparedConsumption(world, water, chunk));
        const auto consumed_bytes = Persistence::SerializeChunkRecordPayloadJson(*chunk);
        // Even a retained late producer can only change retired derived storage.
        ComputeHighWaterSeedInputs(*previous, chunk->get_coords(), world);
        EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*chunk), consumed_bytes);
    }
}

TEST(WaterSeedInputs, CommittedReadPreparationRespectsWaterAndPresetEligibility) {
    JobSystem jobs;
    jobs.startup(1);
    for (const bool workers : {false, true}) {
        for (const bool lakes : {false, true}) {
            for (const int resolution : {2, 4, 8, 16}) {
                for (const bool initialized : {false, true}) {
                    SCOPED_TRACE(::testing::Message() << workers << ',' << lakes << ','
                                                      << resolution << ',' << initialized);
                    auto params = SeedParams();
                    params.lakes_enabled = lakes;
                    SHIELD_WorldSystem world(workers ? &jobs : nullptr, nullptr, params, 777);
                    WaterSystem water(workers ? &jobs : nullptr, &world);
                    water.SetSimResolution(resolution);
                    world.SetWaterSystem(&water);
                    world.set_durable_residency(true);
                    const IVec3 coords(-4, 0, -2);
                    auto saved = std::make_shared<Chunk>(coords);
                    world.GenerateChunkData(*saved);
                    if (initialized)
                        water.InitializeGeneratedWater(*saved);
                    saved->normalize_for_park();
                    const auto bytes = Persistence::SerializeChunkRecordPayloadJson(*saved);
                    world.remember_durable_chunks({coords});
                    world.set_durable_chunk_loader([&](const IVec3&) { return saved; }, {});
                    ASSERT_TRUE(world.restore_authoritative_chunk(coords));
                    ASSERT_FALSE(world.durable_read_failed());
                    EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*saved), bytes);
                    EXPECT_EQ(saved->water_seed_inputs() != nullptr,
                              lakes && resolution == 16 && !initialized);
                }
            }
        }
    }
}

TEST(WaterSeedInputs, CommittedReadPreparationRefusesInvalidPayloadsBeforeSamplingOrAdoption) {
    JobSystem jobs;
    jobs.startup(1);
    for (const bool workers : {false, true}) {
        for (int failure = 0; failure < 4; ++failure) {
            SCOPED_TRACE(::testing::Message() << workers << ',' << failure);
            SHIELD_WorldSystem world(workers ? &jobs : nullptr, nullptr, SeedParams(), 777);
            WaterSystem water(workers ? &jobs : nullptr, &world);
            world.SetWaterSystem(&water);
            world.set_durable_residency(true);
            const IVec3 coords(-4, 0, -2);
            auto invalid =
                failure == 0
                    ? std::shared_ptr<Chunk>{}
                    : std::make_shared<Chunk>(failure == 1 ? coords + IVec3(1, 0, 0) : coords);
            if (failure == 1)
                world.GenerateChunkData(*invalid);
            world.remember_durable_chunks({coords});
            unsigned reads = 0, faults = 0;
            world.set_durable_chunk_loader(
                [&](const IVec3&) -> std::shared_ptr<Chunk> {
                    ++reads;
                    if (failure == 3)
                        throw std::runtime_error("unreadable committed chunk");
                    return invalid;
                },
                [&](const std::string&) { ++faults; });
            const auto before = world.debug_water_state_hash().hash;
            ASSERT_TRUE(world.restore_authoritative_chunk(coords));
            EXPECT_TRUE(world.durable_read_failed());
            EXPECT_EQ(reads, 1u);
            EXPECT_EQ(faults, 1u);
            EXPECT_EQ(world.find_streamed_chunk(coords), nullptr);
            EXPECT_EQ(world.debug_water_state_hash().hash, before);
            if (invalid) {
                EXPECT_FALSE(invalid->water_seed_inputs());
            }
            EXPECT_TRUE(world.restore_authoritative_chunk(coords));
            EXPECT_EQ(reads, 1u);
            EXPECT_EQ(faults, 1u);
        }
    }
}

TEST(WaterSeedInputs, ReadOnlyCommittedProbesLeaveSeedPreparationToRestoration) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, SeedParams(), 777);
    WaterSystem water(&jobs, &world);
    world.SetWaterSystem(&water);
    world.set_durable_residency(true);
    const IVec3 coords(-4, 0, -2);
    auto saved = std::make_shared<Chunk>(coords);
    world.GenerateChunkData(*saved);
    saved->normalize_for_park();
    const auto bytes = Persistence::SerializeChunkRecordPayloadJson(*saved);
    world.remember_durable_chunks({coords});
    unsigned reads = 0;
    world.set_durable_chunk_loader(
        [&](const IVec3&) {
            ++reads;
            return saved;
        },
        {});
    EXPECT_EQ(world.find_authoritative_chunk(coords), saved);
    EXPECT_EQ(world.inspect_water_column(coords), saved);
    EXPECT_EQ(reads, 2u);
    EXPECT_FALSE(saved->water_seed_inputs());
    EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*saved), bytes);
    ASSERT_TRUE(world.restore_authoritative_chunk(coords));
    EXPECT_EQ(reads, 3u);
    ASSERT_NO_FATAL_FAILURE(ExpectPreparedConsumption(world, water, saved));
}

TEST(WaterSeedInputs, BootSurfaceJobsPrepareHighInputsAndMediumKeepsExistingPath) {
    for (const int resolution : {8, 16}) {
        SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
        WaterSystem water(nullptr, &world);
        Systems::PhysicsSystem physics;
        water.SetSimResolution(resolution);
        world.SetWaterSystem(&water);
        ASSERT_TRUE(world.EnsureSurfaceReadyNear(Vec3(-48.0f, 0.0f, -32.0f), &physics, 0, 0));
        const auto chunks = world.snapshot_streamed_chunks();
        ASSERT_FALSE(chunks.empty());
        for (const auto& chunk : chunks) {
            ASSERT_TRUE(chunk);
            EXPECT_FALSE(chunk->has_water_sim.load());
            if (resolution == 16) {
                ASSERT_TRUE(chunk->water_seed_inputs());
                EXPECT_TRUE(chunk->water_seed_inputs()->ready.load(std::memory_order_acquire));
            } else {
                EXPECT_FALSE(chunk->water_seed_inputs());
            }
        }
    }
}

TEST(WaterSeedInputs, BootSurfaceAndGenerationJobsRespectPresetAndResolutionEligibility) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool threaded : {false, true}) {
        for (const bool lakes : {false, true}) {
            for (const int resolution : {2, 4, 8, 16}) {
                const bool eligible = lakes && resolution == 16;
                auto params = SeedParams();
                params.lakes_enabled = lakes;
                SHIELD_WorldSystem world(threaded ? &jobs : nullptr, nullptr, params, 777);
                WaterSystem water(threaded ? &jobs : nullptr, &world);
                Systems::PhysicsSystem physics;
                water.SetSimResolution(resolution);
                ASSERT_EQ(water.sim_resolution(), resolution);
                world.SetWaterSystem(&water);
                const IVec3 generated_coords(10, 0, 10);
                world.dispatch_generation_jobs(std::vector<IVec3>{generated_coords});
                world.wait_for_streaming_jobs();
                const auto generated = world.find_streamed_chunk(generated_coords);
                ASSERT_TRUE(generated);
                EXPECT_EQ(generated->water_seed_inputs() != nullptr, eligible);
                if (eligible) {
                    ASSERT_TRUE(generated->water_seed_inputs());
                    EXPECT_TRUE(generated->water_seed_inputs()->ready_for(resolution));
                }
                ASSERT_TRUE(
                    world.EnsureSurfaceReadyNear(Vec3(-48.0f, 0.0f, -32.0f), &physics, 0, 0));
                const auto chunks = world.snapshot_streamed_chunks();
                ASSERT_FALSE(chunks.empty());
                for (const auto& chunk : chunks) {
                    ASSERT_TRUE(chunk);
                    EXPECT_EQ(chunk->water_seed_inputs() != nullptr, eligible);
                    if (eligible) {
                        ASSERT_TRUE(chunk->water_seed_inputs());
                        EXPECT_TRUE(chunk->water_seed_inputs()->ready_for(resolution));
                    }
                }
            }
        }
    }
    jobs.shutdown();
}

// Regional scheduling owns water in every shipped session, and its update returns before the
// per-chunk initialization that is the only reader of a staged payload. A payload staged there
// would cost about two thousand samples per column and stay on the chunk for nothing.
TEST(WaterSeedInputs, RegionalSchedulingStagesNoPayloadAndDoesNoSeedWork) {
    JobSystem jobs;
    jobs.startup(2);
    std::vector<std::string> staged_records;
    for (const bool regional : {false, true}) {
        auto params = SeedParams();
        params.lakes_enabled = true;
        SHIELD_WorldSystem world(&jobs, nullptr, params, 777);
        WaterSystem water(&jobs, &world);
        Systems::PhysicsSystem physics;
        water.SetSimResolution(16);
        water.SetRegionalScheduling(regional);
        ASSERT_EQ(water.regional_scheduling(), regional);
        world.SetWaterSystem(&water);
        const std::vector<IVec3> coords{IVec3(10, 0, 10), IVec3(10, -1, 10), IVec3(-3, 0, 5)};
        world.dispatch_generation_jobs(coords);
        world.wait_for_streaming_jobs();
        std::vector<std::string> records;
        for (const auto& position : coords) {
            const auto chunk = world.find_streamed_chunk(position);
            ASSERT_TRUE(chunk);
            records.push_back(Persistence::SerializeChunkRecordPayloadJson(*chunk));
        }
        if (regional) {
            EXPECT_EQ(records, staged_records);
        } else {
            staged_records = std::move(records);
        }
        ASSERT_TRUE(world.EnsureSurfaceReadyNear(Vec3(-48.0f, 0.0f, -32.0f), &physics, 0, 0));
        for (const auto& chunk : world.snapshot_streamed_chunks()) {
            ASSERT_TRUE(chunk);
            EXPECT_EQ(chunk->water_seed_inputs() != nullptr, !regional);
        }
        const auto work = world.water_seed_work();
        if (regional) {
            EXPECT_EQ(work.total_requested(), 0u);
            EXPECT_EQ(work.total_computed(), 0u);
            EXPECT_EQ(work.height_samples(), 0u);
        } else {
            EXPECT_GT(work.total_requested(), 0u);
        }
    }
    jobs.shutdown();
}

TEST(WaterSeedInputs, AdoptionDropsInputsFromTheProducingWorld) {
    SeedFixture source;
    auto chunk = source.chunks().begin()->second;
    source.prepare(*chunk);
    SHIELD_WorldSystem destination(nullptr, nullptr, SeedParams(), 778);
    EXPECT_EQ(source.world().water_seed_terrain_generation(),
              destination.water_seed_terrain_generation());
    ASSERT_TRUE(destination.adopt_streamed_chunk(chunk));
    EXPECT_FALSE(chunk->water_seed_inputs());
}

// Occupy every real worker until the owner has queued a bounded input batch.
// Release is unconditional, including assertion failures, before joining jobs.
class BlockedSeedWorkers {
    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        int entered = 0;
        bool release = false;
    };
    std::shared_ptr<Gate> m_gate = std::make_shared<Gate>();
    JobSystem m_jobs;

public:
    BlockedSeedWorkers() {
        m_jobs.startup(2);
        for (int i = 0; i < 2; ++i) {
            m_jobs.dispatch([gate = m_gate] {
                std::unique_lock lock(gate->mutex);
                ++gate->entered;
                gate->changed.notify_all();
                gate->changed.wait(lock, [&gate] { return gate->release; });
            });
        }
        std::unique_lock lock(m_gate->mutex);
        m_gate->changed.wait(lock, [this] { return m_gate->entered == 2; });
    }
    ~BlockedSeedWorkers() {
        release();
        m_jobs.shutdown();
    }
    JobSystem& jobs() {
        return m_jobs;
    }
    void release() {
        {
            std::lock_guard lock(m_gate->mutex);
            m_gate->release = true;
        }
        m_gate->changed.notify_all();
    }
};

TEST(WaterSeedInputs, BootMediumAndHighFallbackQueueBoundedInputsBeforeOwnerPublication) {
    for (const int resolution : {8, 16}) {
        for (const bool heightmap : {false, true}) {
            BlockedSeedWorkers workers;
            SeedFixture parallel(67, &workers.jobs());
            SeedFixture serial(67);
            parallel.water().SetSimResolution(resolution);
            serial.water().SetSimResolution(resolution);
            parallel.water().SetBootSettleMode(true);
            serial.water().SetBootSettleMode(true);
            for (const auto& [id, chunk] : parallel.chunks()) {
                if (heightmap) {
                    parallel.world().GenerateChunkData(*chunk, 2);
                    serial.world().GenerateChunkData(*serial.chunks().at(id), 2);
                    chunk->current_lod.store(0);
                    serial.chunks().at(id)->current_lod.store(0);
                }
                chunk->is_water_sleeping.store(true);
                serial.chunks().at(id)->is_water_sleeping.store(true);
            }
            std::atomic<bool> finished{false};
            std::thread owner([&] {
                parallel.tick();
                finished.store(true, std::memory_order_release);
            });
            std::size_t queued = 0;
            while (!finished.load(std::memory_order_acquire)) {
                queued = workers.jobs().get_runtime_stats().queue_depth;
                if (queued != 0)
                    break;
                std::this_thread::yield();
            }
            // A serial boot regression completes without ever submitting input jobs.
            EXPECT_EQ(queued, 64u);
            for (const auto& [id, chunk] : parallel.chunks()) {
                EXPECT_FALSE(chunk->has_water_sim.load());
                EXPECT_TRUE(chunk->water_bed_mm.empty());
                EXPECT_TRUE(chunk->water_rest_level.empty());
                EXPECT_TRUE(serial.chunks().at(id)->water_bed_mm.empty());
            }
            std::thread shutdown;
            if (resolution == 16 && !heightmap) {
                // Shutdown drains the queued batch; later batches are rejected.
                // Both outcomes must finish before owner publication can return.
                shutdown = std::thread([&workers] { workers.jobs().shutdown(); });
                while (workers.jobs().get_runtime_stats().accepting_jobs)
                    std::this_thread::yield();
            }
            workers.release();
            owner.join();
            if (shutdown.joinable())
                shutdown.join();
            serial.tick();
            ExpectSameWater(parallel, serial);
            EXPECT_EQ(parallel.world().debug_water_state_hash().water_chunks, 67u);
            EXPECT_EQ(parallel.water().cells_stepped_last_update(), 0u);
        }
    }
}

TEST(WaterSeedInputs, BootMixedReadyStaleAndLateInputsKeepSerialHashTrajectory) {
    JobSystem jobs;
    jobs.startup(2);
    {
        SeedFixture parallel(67, &jobs);
        SeedFixture serial(67);
        parallel.water().SetBootSettleMode(true);
        serial.water().SetBootSettleMode(true);
        std::vector<std::shared_ptr<HighWaterSeedInputs>> late;
        std::size_t index = 0;
        for (const auto& [id, chunk] : parallel.chunks()) {
            parallel.prepare(*chunk, index % 3 != 2);
            if (index % 3 == 1) {
                chunk->mark_voxel_data_dirty();
                serial.chunks().at(id)->mark_voxel_data_dirty();
            } else if (index % 3 == 2) {
                auto inputs = chunk->take_water_seed_inputs();
                late.push_back(inputs);
                chunk->stage_water_seed_inputs(std::move(inputs));
            }
            ++index;
        }
        for (int tick = 0; tick < 3; ++tick) {
            parallel.tick();
            serial.tick();
            ExpectSameWater(parallel, serial);
            if (tick == 0) {
                EXPECT_EQ(parallel.water().dbg_seed_attribution().precomputed_columns, 23u);
                EXPECT_EQ(parallel.water().dbg_seed_attribution().stale_columns, 22u);
                EXPECT_EQ(parallel.water().dbg_seed_attribution().fallback_columns, 44u);
                for (const auto& [id, chunk] : parallel.chunks()) {
                    EXPECT_FALSE(chunk->water_seed_inputs());
                    EXPECT_EQ(chunk->water_bed_mm, serial.chunks().at(id)->water_bed_mm);
                }
                // Late producers finish into retired storage, never into live grids.
                for (auto& inputs : late)
                    ComputeHighWaterSeedInputs(*inputs, IVec3(-4, 0, -2), parallel.world());
            }
        }
    }
    jobs.shutdown();
}

TEST(WaterSeedInputs, RejectedBootDispatchUsesOwnedInputsAndPausedBootDoesNothing) {
    JobSystem stopped_jobs;
    for (const int resolution : {2, 4, 8, 16}) {
        SeedFixture rejected(7, &stopped_jobs);
        SeedFixture serial(7);
        rejected.water().SetSimResolution(resolution);
        ASSERT_EQ(rejected.water().sim_resolution(), resolution);
        serial.water().SetSimResolution(resolution);
        ASSERT_EQ(serial.water().sim_resolution(), resolution);
        rejected.water().SetBootSettleMode(true);
        serial.water().SetBootSettleMode(true);
        rejected.water().SetBootPaused(true);
        rejected.tick();
        EXPECT_EQ(rejected.world().debug_water_state_hash().water_chunks, 0u);
        rejected.water().SetBootPaused(false);
        rejected.tick();
        serial.tick();
        ExpectSameWater(rejected, serial);
    }
}

TEST(WaterSeedInputs, DetachedSamplerSurvivesSourceResetPrefetchAndDestruction) {
    BlockedSeedWorkers workers;
    auto params = SeedParams();
    params.hydro_enabled = true;
    params.hydro_iterations = 1;
    params.rivers_enabled = true;
    params.island_mask_enabled = true;
    params.biomes_enabled = true;
    params.biome_relief_enabled = true;
    params.cliffs_enabled = true;
    params.surface_breaks_enabled = true;
    JobSystem prefetch_jobs;
    prefetch_jobs.startup(1);
    auto world = std::make_unique<SHIELD_WorldSystem>(&prefetch_jobs, nullptr, params, 777);
    // An in-flight prefetch must not become a callback on the detached sampler.
    world->PrefetchHydroRegions(-48.0f, -32.0f, 0.0f);
    auto sampler = world->capture_water_seed_sampler();
    std::weak_ptr<const SHIELD_WorldSystem> lifetime = sampler;
    HighWaterSeedInputs expected;
    {
        const auto scope = world->acquire_worldgen_sample_scope();
        ComputeHighWaterSeedInputs(expected, IVec3(-4, 0, -2), *world);
    }
    auto output = std::make_shared<HighWaterSeedInputs>();
    const auto handle = workers.jobs().dispatch_batch({[sampler, output] {
        ComputeHighWaterSeedInputs(*output, IVec3(-4, 0, -2), *sampler);
    }});
    sampler.reset();
    EXPECT_FALSE(lifetime.expired());
    EXPECT_FALSE(output->ready.load(std::memory_order_acquire));
    world->set_seed(778);
    params.height_offset += 5.0f;
    world->set_params(params);
    world.reset();
    prefetch_jobs.shutdown();
    EXPECT_FALSE(lifetime.expired());
    EXPECT_FALSE(output->ready.load(std::memory_order_acquire));
    workers.release();
    workers.jobs().wait(handle);
    workers.jobs().shutdown();
    EXPECT_TRUE(lifetime.expired());
    ASSERT_TRUE(output->ready.load(std::memory_order_acquire));
    EXPECT_EQ(output->terrain, expected.terrain);
    EXPECT_EQ(output->rest, expected.rest);
}

TEST(WaterSeedInputs, BoundedSamplerRefusesUnsupportedResolutionAndPartialTerrain) {
    SeedFixture fixture;
    for (const int resolution : {-1, 0, 1, 3, 17, 32, std::numeric_limits<int>::max()}) {
        HighWaterSeedInputs inputs;
        inputs.terrain.fill(123.0f);
        inputs.rest.fill(456.0f);
        ComputeWaterSeedInputs(inputs, IVec3(0), resolution, fixture.world());
        EXPECT_FALSE(inputs.ready.load(std::memory_order_acquire));
        EXPECT_EQ(inputs.resolution, 0);
        EXPECT_FALSE(inputs.ready_for(resolution));
        EXPECT_TRUE(std::all_of(inputs.terrain.begin(), inputs.terrain.end(), [](float value) {
            return value == 123.0f;
        }));
        EXPECT_TRUE(std::all_of(
            inputs.rest.begin(), inputs.rest.end(), [](float value) { return value == 456.0f; }));
    }
    HighWaterSeedInputs inputs;
    const std::array<float, 63> partial{};
    ComputeWaterSeedInputs(inputs, IVec3(0), 8, fixture.world(), partial);
    EXPECT_FALSE(inputs.ready.load(std::memory_order_acquire));
    EXPECT_EQ(inputs.terrain, (std::array<float, 256>{}));
    EXPECT_EQ(inputs.rest, (std::array<float, 256>{}));
    const std::array<float, 65> excess{};
    ComputeWaterSeedInputs(inputs, IVec3(0), 8, fixture.world(), excess);
    EXPECT_FALSE(inputs.ready.load(std::memory_order_acquire));
    EXPECT_EQ(inputs.resolution, 0);
    EXPECT_EQ(inputs.terrain, (std::array<float, 256>{}));
    EXPECT_EQ(inputs.rest, (std::array<float, 256>{}));
}

TEST(WaterSeedInputs, ReadinessRequiresPublishedSupportedAndMatchingResolution) {
    SeedFixture fixture;
    for (const int resolution : {2, 4, 8, 16}) {
        HighWaterSeedInputs inputs;
        inputs.resolution = resolution;
        EXPECT_FALSE(inputs.ready_for(resolution));
        const auto scope = fixture.world().acquire_worldgen_sample_scope();
        ComputeWaterSeedInputs(inputs, IVec3(0), resolution, fixture.world());
        ASSERT_TRUE(inputs.ready.load(std::memory_order_acquire));
        EXPECT_EQ(inputs.resolution, resolution);
        for (const int requested : {0, 2, 4, 8, 16, 32})
            EXPECT_EQ(inputs.ready_for(requested), requested == resolution);
    }
    HighWaterSeedInputs unknown;
    unknown.ready.store(true, std::memory_order_release);
    EXPECT_FALSE(unknown.ready_for(16));
    HighWaterSeedInputs oversized;
    oversized.resolution = 32;
    oversized.ready.store(true, std::memory_order_release);
    EXPECT_FALSE(oversized.ready_for(32));
}
TEST(WaterSeedInputs, ExplicitBedOwnersWorkBeforeUpdateAndPreserveSaturatedEditCounts) {
    SeedFixture fixture(2);
    fixture.water().SetSimResolution(8);
    auto owner_it = fixture.chunks().begin();
    auto& owner = *owner_it->second;
    const auto& untouched = *std::next(owner_it)->second;
    fixture.water().InitializeGeneratedWater(owner);
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> owners{
        {owner.get_id(), owner_it->second}};
    const Vec3 center = Vec3(owner.get_coords() * IVec3(16, 0, 16)) + Vec3(8, 0, 8);
    const auto voxel_before = owner.voxel_revision();
    const auto seed_generation = owner.water_seed_edit_generation();
    std::uint64_t epoch = 0;
    for (const bool lower : {false, true}) {
        const auto limit = lower ? std::numeric_limits<std::int32_t>::min()
                                 : std::numeric_limits<std::int32_t>::max();
        owner.water_bed_mm.assign(64, lower ? limit + 1 : limit - 1);
        for (int edit = 0; edit < 2; ++edit) {
            const auto stamp = owner.authority_hash_revision();
            owner.is_water_sleeping.store(true);
            owner.water_mesh_generated.store(true);
            fixture.prepare(owner);
            EXPECT_EQ(fixture.water().EditTerrainBed(center, lower ? -1 : 1, 16.0f, &owners), 64);
            EXPECT_EQ(owner.water_bed_mm, std::vector<std::int32_t>(64, limit));
            EXPECT_EQ(fixture.water().water_epoch(), ++epoch);
            EXPECT_EQ(owner.authority_hash_revision(), stamp + 1);
            EXPECT_TRUE(owner.has_water_authority());
            EXPECT_FALSE(owner.is_water_sleeping.load());
            EXPECT_FALSE(owner.water_mesh_generated.load());
            EXPECT_FALSE(owner.water_seed_inputs());
            EXPECT_EQ(owner.voxel_revision(), voxel_before);
            EXPECT_EQ(owner.water_seed_edit_generation(), seed_generation);
        }
    }
    EXPECT_FALSE(untouched.has_water_sim.load());
    EXPECT_FALSE(untouched.has_water_authority());
    // Supplying an edit map does not bind later queries or implicit edits to its lifetime.
    EXPECT_EQ(fixture.water().EditTerrainBed(center, 1, 16.0f), 0);
}

TEST(WaterSeedInputs, SourceColumnRoutingIsOptInAndWaterMutationsPreserveVoxels) {
    for (const bool deterministic_authority : {false, true}) {
        SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
        WaterSystem water(nullptr, &world);
        water.SetSimResolution(8);
        entt::registry registry;
        std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks;
        const std::vector<float> terrain(64, 100.0f);
        for (const int height : {0, 3}) {
            auto chunk = std::make_shared<Chunk>(IVec3(0, height, 0));
            water.InitializeGeneratedWater(*chunk, terrain);
            chunk->water_depth_mm.assign(64, 0);
            chunk->is_water_sleeping.store(true);
            chunks.emplace(chunk->get_id(), std::move(chunk));
        }
        const auto source = registry.create();
        registry.emplace<Components::TransformComponent>(source).position = Vec3(8, 56, 8);
        registry.emplace<Components::FlowingWaterSourceComponent>(source).flow_rate = 120.0f;
        if (deterministic_authority) {
            for (const float height : {std::numeric_limits<float>::quiet_NaN(),
                                       std::numeric_limits<float>::infinity()}) {
                const auto invalid = registry.create();
                registry.emplace<Components::TransformComponent>(invalid).position =
                    Vec3(8, height, 8);
                registry.emplace<Components::FlowingWaterSourceComponent>(invalid).flow_rate =
                    120.0f;
            }
        }
        water.update(registry, chunks, deterministic_authority);
        // 120 m^3/s * 1/30 s / 4 m^2 = 1 m = 1000 mm in the selected column.
        EXPECT_EQ(water.debug_source_injected_mm(), 1000);
        for (const auto& [id, chunk] : chunks) {
            (void)id;
            const bool selected = chunk->get_coords().y == (deterministic_authority ? 0 : 3);
            EXPECT_EQ(std::accumulate(chunk->water_depth_mm.begin(),
                                      chunk->water_depth_mm.end(),
                                      std::int64_t{0}),
                      selected ? 1000 : 0);
            EXPECT_EQ(chunk->has_water_authority(), deterministic_authority && selected);
            EXPECT_EQ(chunk->voxel_revision(), 0u);
        }
        if (deterministic_authority) {
            auto& owner = *chunks.at(Chunk::calculate_id(IVec3(0)));
            auto stamp = owner.authority_hash_revision();
            water.apply_displacement(Vec3(7, 0, 7), 0.1f);
            EXPECT_GT(owner.authority_hash_revision(), stamp);
            EXPECT_EQ(owner.voxel_revision(), 0u);
            stamp = owner.authority_hash_revision();
            ASSERT_TRUE(water.ResizeSimulationGrid(owner, Systems::WaterDetailLevel::High));
            EXPECT_EQ(owner.authority_hash_revision(), stamp + 1);
            EXPECT_EQ(owner.voxel_revision(), 0u);
            stamp = owner.authority_hash_revision();
            ASSERT_TRUE(water.ResizeSimulationGrid(owner, Systems::WaterDetailLevel::Off));
            EXPECT_EQ(owner.authority_hash_revision(), stamp + 1);
            EXPECT_EQ(owner.voxel_revision(), 0u);
        }
    }
}

// Each source must fill the cell that contains it, on both sides of zero and at chunk borders.
TEST(WaterSeedInputs, SourcesFillTheirOwnCellAcrossSignsAndChunkBorders) {
    const float before_zero = std::nextafter(0.0f, -1.0f);
    const std::array positions{-32.0f,
                               -31.5f,
                               -17.0f,
                               -16.5f,
                               -16.0f,
                               -15.5f,
                               -1.5f,
                               -1.0f,
                               -0.5f,
                               before_zero,
                               0.0f,
                               0.5f,
                               1.5f,
                               15.0f,
                               15.5f,
                               16.0f,
                               16.5f,
                               31.75f};
    for (const bool deterministic_authority : {false, true}) {
        for (const int resolution : {4, 8, 16}) {
            for (const float along : positions) {
                for (const bool swap : {false, true}) {
                    // 5.5 lies in chunk 0 on the other axis.
                    const Vec3 position = swap ? Vec3(5.5f, 0, along) : Vec3(along, 0, 5.5f);
                    SCOPED_TRACE(::testing::Message()
                                 << "x " << position.x << " z " << position.z << " resolution "
                                 << resolution << " admitted " << deterministic_authority);
                    SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
                    WaterSystem water(nullptr, &world);
                    water.SetSimResolution(resolution);
                    const auto cells = static_cast<std::size_t>(resolution * resolution);
                    const std::vector<float> terrain(cells, 100.0f);
                    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks;
                    for (int c = -2; c <= 1; ++c) {
                        auto chunk =
                            std::make_shared<Chunk>(swap ? IVec3(0, 0, c) : IVec3(c, 0, 0));
                        water.InitializeGeneratedWater(*chunk, terrain);
                        chunk->water_depth_mm.assign(cells, 0);
                        chunk->is_water_sleeping.store(true);
                        chunks.emplace(chunk->get_id(), std::move(chunk));
                    }
                    entt::registry registry;
                    const auto source = registry.create();
                    registry.emplace<Components::TransformComponent>(source).position = position;
                    // One metre in one cell. A tick moves about a tenth of it over each edge, so
                    // the source cell stays the deepest.
                    const float cell = 16.0f / static_cast<float>(resolution);
                    registry.emplace<Components::FlowingWaterSourceComponent>(source).flow_rate =
                        30.0f * cell * cell;
                    water.update(registry, chunks, deterministic_authority);
                    ASSERT_EQ(water.debug_source_injected_mm(), 1000);
                    std::int32_t deepest = 0;
                    Vec3 corner(0);
                    for (const auto& [id, chunk] : chunks) {
                        (void)id;
                        ASSERT_EQ(chunk->water_depth_mm.size(), cells);
                        for (std::size_t i = 0; i < cells; ++i) {
                            if (chunk->water_depth_mm[i] <= deepest)
                                continue;
                            deepest = chunk->water_depth_mm[i];
                            const auto column = static_cast<int>(i) % resolution;
                            const auto row = static_cast<int>(i) / resolution;
                            corner =
                                Vec3(chunk->get_coords() * 16) +
                                Vec3(static_cast<float>(column), 0, static_cast<float>(row)) * cell;
                        }
                    }
                    EXPECT_GT(deepest, 500);
                    EXPECT_TRUE(position.x >= corner.x && position.x < corner.x + cell);
                    EXPECT_TRUE(position.z >= corner.z && position.z < corner.z + cell);
                }
            }
        }
    }
}

TEST(WaterSeedInputs, AdmittedEditedHeightmapsIgnoreRendererLodAndInsertionOrder) {
    for (const int resolution : {2, 4, 8, 16}) {
        SeedFixture forward(10), reverse(10);
        forward.water().SetSimResolution(resolution);
        reverse.water().SetSimResolution(resolution);
        std::vector<ChunkID> ids;
        for (auto* fixture : {&forward, &reverse}) {
            for (const auto& [id, chunk] : fixture->chunks()) {
                chunk->mark_voxel_data_dirty();
                chunk->heightmap_data.resize(17u * 17u);
                for (int z = 0; z < 17; ++z) {
                    for (int x = 0; x < 17; ++x) {
                        chunk->heightmap_data[static_cast<std::size_t>(z * 17 + x)] =
                            -8.0f + static_cast<float>(x) * 0.25f + static_cast<float>(z) * 0.5f;
                    }
                }
                chunk->current_lod.store(fixture == &forward ? 0 : 2);
                if (fixture == &forward) {
                    // Ready analytic inputs must not override the edited heightmap.
                    fixture->prepare(*chunk);
                    ids.push_back(id);
                }
            }
        }
        std::sort(ids.begin(), ids.end());
        std::unordered_map<ChunkID, std::shared_ptr<Chunk>> reverse_chunks;
        reverse_chunks.reserve(64);
        for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
            reverse_chunks.emplace(*it, reverse.chunks().at(*it));
        }
        entt::registry registry;
        for (std::size_t tick = 0; tick < 2; ++tick) {
            forward.tick(true);
            reverse.water().update(registry, reverse_chunks, true);
            ExpectSameWater(forward, reverse);
            for (std::size_t index = 0; index < ids.size(); ++index) {
                const auto& chunk = *forward.chunks().at(ids[index]);
                const bool admitted = index < (tick + 1) * 6;
                EXPECT_EQ(chunk.has_water_sim.load(), admitted);
                EXPECT_EQ(chunk.has_water_authority(), admitted);
                EXPECT_EQ(chunk.voxel_revision(), 1u);
                if (admitted) {
                    for (int z = 0; z < resolution; ++z) {
                        for (int x = 0; x < resolution; ++x) {
                            const float step = 16.0f / static_cast<float>(resolution);
                            const float height = -8.0f +
                                                 (static_cast<float>(x) + 0.5f) * step * 0.25f +
                                                 (static_cast<float>(z) + 0.5f) * step * 0.5f;
                            const auto cell = static_cast<std::size_t>(z * resolution + x);
                            EXPECT_EQ(
                                std::bit_cast<std::uint32_t>(chunk.water_sim_terrain_height[cell]),
                                std::bit_cast<std::uint32_t>(height));
                            EXPECT_EQ(chunk.water_bed_mm[cell],
                                      static_cast<std::int32_t>(std::lround(height * 1000.0f)));
                        }
                    }
                }
            }
        }
    }
}

TEST(WaterSeedInputs, AdmittedPreparationVisitsOnlyParticipatingChunks) {
    SeedFixture fixture(32);
    entt::registry registry;
    const auto& selected = *fixture.chunks().begin();
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> participating{selected};
    fixture.water().update(registry, participating, true);
    EXPECT_EQ(fixture.water().grid_candidates_visited_last_update(), 1u);
    EXPECT_EQ(fixture.water().cells_stepped_last_update(), 256u);
    for (const auto& [id, chunk] : fixture.chunks()) {
        EXPECT_EQ(chunk->has_water_sim.load(), id == selected.first);
    }
    fixture.water().SetBootPaused(true);
    fixture.water().update(registry, participating, true);
    EXPECT_EQ(fixture.water().grid_candidates_visited_last_update(), 0u);
    EXPECT_EQ(fixture.water().cells_stepped_last_update(), 0u);
    fixture.water().SetBootPaused(false);
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> empty;
    fixture.water().update(registry, empty, true);
    EXPECT_EQ(fixture.water().grid_candidates_visited_last_update(), 0u);
}

TEST(WaterSeedInputs, IncompleteEditedHeightmapsUseOwnedFallbackInputs) {
    for (const int resolution : {2, 4, 8, 16}) {
        for (const std::size_t size : {0u, 1u, 288u, 290u}) {
            SeedFixture fallback, prepared;
            for (auto* fixture : {&fallback, &prepared}) {
                fixture->water().SetSimResolution(resolution);
                auto& chunk = *fixture->chunks().begin()->second;
                chunk.mark_voxel_data_dirty();
                chunk.current_lod.store(2);
                chunk.heightmap_data.assign(size, 10000.0f);
                if (fixture == &prepared) {
                    fixture->prepare(chunk);
                }
                fixture->tick(true);
            }
            ExpectSameWater(fallback, prepared);
            const auto& chunk = *fallback.chunks().begin()->second;
            for (const auto bed : chunk.water_bed_mm) {
                EXPECT_NE(bed, 10000000);
            }
        }
    }
}

TEST(WaterSeedInputs, GeneratedInitializationMatchesInlineSeedWithoutAdvancingScheduler) {
    for (const int resolution : {2, 4, 8, 16}) {
        for (const int supplied_terrain : {0, 1, 2, 3}) {
            SeedFixture generated, inline_path;
            generated.water().SetSimResolution(resolution);
            inline_path.water().SetSimResolution(resolution);
            generated.water().SetSimWindowCursor(12345);
            auto& chunk = *generated.chunks().begin()->second;
            chunk.current_lod.store(3);
            chunk.mark_voxel_data_dirty();
            chunk.mark_water_data_dirty();
            chunk.is_water_sleeping.store(true);
            chunk.ticks_below_threshold = 119;
            chunk.max_water_delta_last_tick = 12.0f;
            const auto stamp = chunk.authority_hash_revision();
            std::vector<float> terrain;
            if (supplied_terrain == 1) {
                const auto coords = chunk.get_coords();
                for (int z = 0; z < resolution; ++z) {
                    for (int x = 0; x < resolution; ++x) {
                        const float wx = static_cast<float>(coords.x * CHUNK_SIZE_X) +
                                         (static_cast<float>(x) + 0.5f) *
                                             (CHUNK_SIZE_X / static_cast<float>(resolution));
                        const float wz = static_cast<float>(coords.z * CHUNK_SIZE_Z) +
                                         (static_cast<float>(z) + 0.5f) *
                                             (CHUNK_SIZE_Z / static_cast<float>(resolution));
                        terrain.push_back(generated.world().GetTerrainHeightAt(wx, wz));
                    }
                }
            }
            if (supplied_terrain >= 2) {
                const auto cells = static_cast<std::size_t>(resolution * resolution);
                terrain.assign(supplied_terrain == 2 ? cells - 1 : cells + 1, 10000.0f);
            }
            generated.water().InitializeGeneratedWater(chunk, terrain);
            inline_path.chunks().begin()->second->is_water_sleeping.store(true);
            inline_path.tick();
            ExpectInlineSeed(generated, resolution);
            ExpectSameWater(generated, inline_path);
            EXPECT_EQ(generated.water().GetSimWindowCursor(), 12345u);
            EXPECT_EQ(generated.water().cells_stepped_last_update(), 0u);
            EXPECT_EQ(chunk.authority_hash_revision(), stamp + 1);
            EXPECT_EQ(chunk.voxel_revision(), 1u);
            EXPECT_FALSE(chunk.is_water_sleeping.load());
            EXPECT_EQ(chunk.ticks_below_threshold, 0);
            EXPECT_FLOAT_EQ(chunk.max_water_delta_last_tick, 0.0f);
        }
    }
}

TEST(WaterSeedInputs, AdmittedBootSeedsIgnoreWorkerCountAndPayloadReadiness) {
    for (const std::size_t workers : {std::size_t{1}, std::size_t{3}}) {
        JobSystem jobs;
        jobs.startup(workers);
        {
            SeedFixture parallel(10, &jobs), inline_path(10);
            parallel.water().SetBootSettleMode(true);
            inline_path.water().SetBootSettleMode(true);
            std::vector<std::weak_ptr<HighWaterSeedInputs>> staged;
            std::size_t prepared_index = 0;
            for (const auto& [id, chunk] : parallel.chunks()) {
                (void)id;
                parallel.prepare(*chunk, prepared_index++ % 2 == 0);
                auto inputs = chunk->take_water_seed_inputs();
                staged.emplace_back(inputs);
                chunk->stage_water_seed_inputs(std::move(inputs));
            }
            for (int tick = 0; tick < 3; ++tick) {
                parallel.tick(true);
                inline_path.tick(true);
                ExpectSameWater(parallel, inline_path);
                EXPECT_EQ(parallel.water().cells_stepped_last_update(), 10u * 256u);
                EXPECT_TRUE(parallel.water().dbg_mass_ok());
                for (const auto& [id, chunk] : parallel.chunks()) {
                    EXPECT_TRUE(chunk->has_water_authority());
                    EXPECT_EQ(chunk->voxel_revision(), 0u);
                    EXPECT_EQ(chunk->authority_stamp(),
                              inline_path.chunks().at(id)->authority_stamp());
                }
            }
            for (const auto& inputs : staged) {
                EXPECT_TRUE(inputs.expired());
            }
        }
        jobs.shutdown();
    }
}

TEST(WaterSeedInputs, AdmittedSourceRejectsInvalidAnchorsAndUsesNegativeFractionalCells) {
    SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
    WaterSystem water(nullptr, &world);
    water.SetSimResolution(8);
    entt::registry registry;
    auto chunk = std::make_shared<Chunk>(IVec3(-1, 0, -1));
    water.InitializeGeneratedWater(*chunk, std::vector<float>(64, 100.0f));
    chunk->is_water_sleeping.store(true);
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> owners{{chunk->get_id(), chunk}};
    const auto add_source = [&](const Vec3& position) {
        const auto entity = registry.create();
        registry.emplace<Components::TransformComponent>(entity).position = position;
        registry.emplace<Components::FlowingWaterSourceComponent>(entity).flow_rate = 120.0f;
    };
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const float min_y = static_cast<float>(Chunk::kPackedMinY) * CHUNK_SIZE_Y;
    const float max_y = (static_cast<float>(Chunk::kPackedMaxY) + 1.0f) * CHUNK_SIZE_Y;
    for (const Vec3& position : {Vec3(nan, 0, -14),
                                 Vec3(-14, nan, -14),
                                 Vec3(-14, 0, nan),
                                 Vec3(inf, 0, -14),
                                 Vec3(-14, inf, -14),
                                 Vec3(-14, 0, inf),
                                 Vec3(16777216.0f, 0, -14),
                                 Vec3(-16777218.0f, 0, -14),
                                 Vec3(-14, 0, 16777216.0f),
                                 Vec3(-14, std::nextafter(min_y, -inf), -14),
                                 Vec3(-14, max_y, -14)}) {
        add_source(position);
    }
    const auto stamp = chunk->authority_stamp();
    water.update(registry, owners, true);
    EXPECT_EQ(water.debug_source_injected_mm(), 0);
    EXPECT_EQ(chunk->authority_stamp(), stamp);
    add_source(Vec3(-14.25f, 56, -14.25f));
    water.update(registry, owners, true);
    EXPECT_EQ(water.debug_source_injected_mm(), 1000);
    EXPECT_GT(chunk->water_depth_mm[0], 0);
    EXPECT_EQ(chunk->water_depth_mm[9], 0);
    EXPECT_TRUE(chunk->has_water_authority());
    EXPECT_EQ(chunk->voxel_revision(), 0u);
}

TEST(WaterSeedInputs, ExplicitEmptyBedOwnersNeverFallBackToPreviouslyBoundChunks) {
    SeedFixture fixture;
    fixture.tick();
    auto& chunk = *fixture.chunks().begin()->second;
    const Vec3 center = Vec3(chunk.get_coords() * IVec3(16, 0, 16)) + Vec3(8, 0, 8);
    const auto beds = chunk.water_bed_mm;
    const auto stamp = chunk.authority_stamp();
    const auto epoch = fixture.water().water_epoch();
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> empty;
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> null_owner{{chunk.get_id(), nullptr}};
    for (const auto* owners : {&empty, &null_owner}) {
        EXPECT_EQ(fixture.water().EditTerrainBed(center, 1, 16.0f, owners), 0);
        EXPECT_EQ(chunk.water_bed_mm, beds);
        EXPECT_EQ(chunk.authority_stamp(), stamp);
        EXPECT_EQ(fixture.water().water_epoch(), epoch);
    }
    EXPECT_EQ(fixture.water().EditTerrainBed(center, 1, 16.0f), 256);
}

TEST(WaterSeedInputs, AdmittedWakeAndStepClaimOnlyWaterOwnership) {
    for (const bool admitted : {false, true}) {
        SHIELD_WorldSystem world(nullptr, nullptr, SeedParams(), 777);
        WaterSystem water(nullptr, &world);
        water.SetSimResolution(8);
        entt::registry registry;
        std::unordered_map<ChunkID, std::shared_ptr<Chunk>> owners;
        for (int x = 0; x < 2; ++x) {
            auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
            water.InitializeGeneratedWater(*chunk, std::vector<float>(64, 100.0f));
            chunk->is_water_sleeping.store(x != 0);
            EXPECT_FALSE(chunk->has_water_authority());
            owners.emplace(chunk->get_id(), std::move(chunk));
        }
        water.update(registry, owners, admitted);
        EXPECT_EQ(water.cells_stepped_last_update(), 128u);
        for (const auto& [id, chunk] : owners) {
            (void)id;
            EXPECT_FALSE(chunk->is_water_sleeping.load());
            EXPECT_EQ(chunk->has_water_authority(), admitted);
            EXPECT_EQ(chunk->voxel_revision(), 0u);
            EXPECT_EQ(chunk->water_bed_mm, std::vector<std::int32_t>(64, 100000));
            EXPECT_EQ(chunk->water_depth_mm, std::vector<std::int32_t>(64, 0));
            EXPECT_EQ(chunk->water_edge_flux, std::vector<std::int32_t>(128, 0));
        }
    }
}

TEST(WaterSeedInputs, GeneratedRiverConsumesPreparedInputsAndSavedDryStateIsNotReseeded) {
    SeedFixture prepared;
    SeedFixture direct;
    auto params = SeedParams();
    params.height_offset = 200.0f;
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    params.lake_threshold = 2.0f;
    prepared.world().set_params(params);
    direct.world().set_params(params);
    prepared.water().SetHydrology(true, 0, 0);
    direct.water().SetHydrology(true, 0, 0);
    auto& chunk = *prepared.chunks().begin()->second;
    chunk.is_water_sleeping.store(true);
    prepared.prepare(chunk);
    prepared.tick();
    ASSERT_EQ(prepared.water().dbg_seed_attribution().precomputed_columns, 1u);
    direct.water().InitializeGeneratedWater(*direct.chunks().begin()->second);
    ExpectSameWater(prepared, direct);
    const float wx = static_cast<float>(chunk.get_coords().x * CHUNK_SIZE_X) + 0.5f;
    const float wz = static_cast<float>(chunk.get_coords().z * CHUNK_SIZE_Z) + 0.5f;
    const auto expected = static_cast<std::int32_t>(
        std::lround(params.river_depth * prepared.world().RiverInfluenceAt(wx, wz) * 1000.0f));
    ASSERT_GT(prepared.world().GetTerrainHeightAt(wx, wz), SEA_LEVEL);
    ASSERT_GT(expected, 20);
    EXPECT_NEAR(chunk.water_depth_mm[0], expected, 1);

    // Persist an intentionally drained grid. The normal load/adopt/update path
    // must retain the saved volume even though worldgen now supplies river water.
    std::fill(chunk.water_depth_mm.begin(), chunk.water_depth_mm.end(), 0);
    chunk.water_level_data = chunk.water_sim_terrain_height;
    chunk.mark_water_data_dirty();
    WorldStreamingState saved;
    ASSERT_TRUE(saved.insert_chunk(prepared.chunks().begin()->second));
    WorldStreamingState restored;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(
        Persistence::SerializeWorldStreamingStateSnapshotJson(saved), restored, errors));
    ASSERT_TRUE(errors.empty());
    const auto loaded = restored.snapshot_chunks();
    ASSERT_EQ(loaded.size(), 1u);
    ASSERT_TRUE(loaded[0]);
    ASSERT_TRUE(loaded[0]->has_water_authority());
    loaded[0]->is_water_sleeping.store(false);
    SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    WaterSystem water(nullptr, &world);
    water.SetHydrology(true, 0, 0);
    ASSERT_TRUE(world.adopt_streamed_chunk(loaded[0]));
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{
        {loaded[0]->get_id(), loaded[0]}};
    entt::registry registry;
    water.update(registry, chunks);
    EXPECT_EQ(loaded[0]->water_depth_mm, std::vector<std::int32_t>(256, 0));
    EXPECT_EQ(water.cells_stepped_last_update(), 256u);
    EXPECT_EQ(water.debug_source_injected_mm(), 0);
}

TEST(WaterSeedInputs, GeneratedRiverDepthIsNonnegativeAndBoundedByCarvedBank) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.base_amplitude = params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    for (const float depth : {-4.0f, 0.0f, 4.0f}) {
        for (const float carve_limit : {0.0f, 1.0f, 10.0f}) {
            params.river_depth = depth;
            params.river_max_carve = carve_limit;
            SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
            WaterSystem water(nullptr, &world);
            Chunk chunk({0, 0, 0});
            water.InitializeGeneratedWater(chunk);
            const float influence = world.RiverInfluenceAt(0.5f, 0.5f);
            const float expected =
                std::min(std::max(0.0f, depth * influence), carve_limit * influence);
            EXPECT_NEAR(chunk.water_depth_mm[0],
                        static_cast<std::int32_t>(std::lround(expected * 1000.0f)),
                        1);
            EXPECT_LE(world.WaterLevelAt(0.5f, 0.5f), params.height_offset);
        }
    }
    params.river_depth = 4.0f;
    params.river_max_carve = 10.0f;
    params.rivers_enabled = false;
    SHIELD_WorldSystem disabled(nullptr, nullptr, params, 777);
    EXPECT_EQ(disabled.WaterLevelAt(0.5f, 0.5f), SEA_LEVEL);
    params.rivers_enabled = true;
    params.height_offset = -100.0f;
    SHIELD_WorldSystem ocean(nullptr, nullptr, params, 777);
    EXPECT_EQ(ocean.WaterLevelAt(0.5f, 0.5f), SEA_LEVEL);
    params.height_offset = 200.0f;
    params.lakes_enabled = true;
    params.lake_threshold = -2.0f;
    // A lake stands below the lowest ground on its shore, here a river bed. On level ground that
    // is the bank offset alone.
    SHIELD_WorldSystem river_lake(nullptr, nullptr, params, 777);
    EXPECT_LT(river_lake.WaterLevelAt(0.5f, 0.5f), params.height_offset - params.lake_bank_offset);
    EXPECT_GT(river_lake.WaterLevelAt(0.5f, 0.5f), SEA_LEVEL);
    params.rivers_enabled = false;
    SHIELD_WorldSystem lake(nullptr, nullptr, params, 777);
    int wet = 0;
    for (float z = 0.5f; z < 1024.0f; z += 32.0f)
        for (float x = 0.5f; x < 1024.0f; x += 32.0f)
            if (const float level = lake.WaterLevelAt(x, z); level > SEA_LEVEL) {
                ++wet;
                EXPECT_EQ(level, params.height_offset - params.lake_bank_offset);
            }
    EXPECT_GT(wet, 0);
}

TEST(WaterSeedInputs, CanonicalSeedBatchMatchesScalarDepthBitsWithRiversAndHydro) {
    auto params = SeedParams();
    params.height_offset = 200.0f;
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    params.lake_threshold = 2.0f;
    params.cliffs_enabled = true;
    for (const bool hydro : {false, true}) {
        SCOPED_TRACE(hydro);
        params.hydro_enabled = hydro;
        const SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
        // Independent oracle: the original scalar quadrature and integer remap.
        const auto scalar_seed = [&world](std::span<std::int32_t> destination,
                                          const IVec3& coords,
                                          int resolution,
                                          bool& river_bearing) {
            std::array<std::int32_t, 256> depths{};
            for (int z = 0; z < 16; ++z) {
                for (int x = 0; x < 16; ++x) {
                    const float wx =
                        static_cast<float>(coords.x * CHUNK_SIZE_X) + static_cast<float>(x) + 0.5f;
                    const float wz =
                        static_cast<float>(coords.z * CHUNK_SIZE_Z) + static_cast<float>(z) + 0.5f;
                    const float rest = world.WaterLevelAt(wx, wz);
                    const float bed = world.GetTerrainHeightAt(wx, wz);
                    river_bearing = river_bearing || rest > bed;
                    const double depth = std::round(static_cast<double>(rest - bed) * 1000.0);
                    // Match the inline initializer's saturating quantization boundary.
                    depths[static_cast<std::size_t>(z * 16 + x)] =
                        std::isnan(depth)
                            ? 0
                            : static_cast<std::int32_t>(std::clamp(
                                  depth,
                                  0.0,
                                  static_cast<double>(std::numeric_limits<std::int32_t>::max())));
                }
            }
            return ResampleWaterDepths(depths, 16, destination, resolution);
        };
        // Include negative chunks and both sides of hydro-region boundaries.
        for (const IVec3 coords :
             {IVec3(-1, 0, -1), IVec3(0), IVec3(31, 0, 31), IVec3(-33, 0, -33)}) {
            SCOPED_TRACE(::testing::Message() << "x=" << coords.x << " z=" << coords.z);
            bool river_bearing = false;
            for (const int resolution : {8, 32, 64}) {
                SCOPED_TRACE(resolution);
                const auto cells = static_cast<std::size_t>(resolution * resolution);
                std::vector<std::int32_t> scalar(cells, -1);
                std::vector<std::int32_t> batched(cells, -1);
                ASSERT_TRUE(scalar_seed(scalar, coords, resolution, river_bearing));
                ASSERT_TRUE(ComputeConservativeWaterSeedDepths(batched, coords, resolution, world));
                EXPECT_EQ(batched, scalar);
            }
            ASSERT_TRUE(river_bearing);
        }
    }
}

TEST(WaterSeedInputs, CanonicalSeedUsesOneHeightBatchAndNoScalarTerrainQueries) {
    struct RecordingSampler {
        mutable std::size_t batch_calls = 0;
        mutable std::size_t scalar_calls = 0;
        mutable std::vector<std::pair<float, float>> batch_positions;
        mutable std::vector<std::pair<float, float>> water_positions;

        float WaterLevelAt(float x, float z) const {
            water_positions.emplace_back(x, z);
            return 0.0f;
        }
        float GetTerrainHeightAt(float, float) const {
            ++scalar_calls;
            return -1.0f;
        }
        void ComputeShapedHeightsAtPositions(const float* xs,
                                             const float* zs,
                                             std::size_t count,
                                             float* beds) const {
            ++batch_calls;
            EXPECT_TRUE(water_positions.empty());
            ASSERT_EQ(count, 256u);
            for (std::size_t cell = 0; cell < count; ++cell) {
                batch_positions.emplace_back(xs[cell], zs[cell]);
                beds[cell] = -1.0f;
            }
        }
    };
    const RecordingSampler sampler;
    const IVec3 coords(-2, 0, 3);
    std::array<std::int32_t, 64> depths{};
    ASSERT_TRUE(ComputeConservativeWaterSeedDepths(depths, coords, 8, sampler));
    EXPECT_EQ(sampler.batch_calls, 1u);
    EXPECT_EQ(sampler.scalar_calls, 0u);
    ASSERT_EQ(sampler.batch_positions.size(), 256u);
    ASSERT_EQ(sampler.water_positions.size(), 256u);
    for (std::size_t cell = 0; cell < 256; ++cell) {
        const float wx =
            static_cast<float>(coords.x * CHUNK_SIZE_X) + static_cast<float>(cell % 16) + 0.5f;
        const float wz =
            static_cast<float>(coords.z * CHUNK_SIZE_Z) + static_cast<float>(cell / 16) + 0.5f;
        EXPECT_EQ(std::bit_cast<std::uint32_t>(sampler.batch_positions[cell].first),
                  std::bit_cast<std::uint32_t>(wx));
        EXPECT_EQ(std::bit_cast<std::uint32_t>(sampler.batch_positions[cell].second),
                  std::bit_cast<std::uint32_t>(wz));
        EXPECT_EQ(sampler.water_positions[cell], sampler.batch_positions[cell]);
    }
    EXPECT_TRUE(
        std::all_of(depths.begin(), depths.end(), [](auto depth) { return depth == 1000; }));
}

TEST(WaterSeedInputs, CanonicalSeedRetainsSubCellChannelAndRoundsVolumeOnce) {
    struct ChannelSampler {
        mutable int water_queries = 0;
        mutable int terrain_queries = 0;
        float WaterLevelAt(float x, float z) const {
            ++water_queries;
            return x == -15.5f && z == -15.5f ? 201.001f : 200.0f;
        }
        float GetTerrainHeightAt(float, float) const {
            ++terrain_queries;
            return 200.0f;
        }
        void ComputeShapedHeightsAtPositions(const float* xs,
                                             const float* zs,
                                             std::size_t count,
                                             float* beds) const {
            for (std::size_t cell = 0; cell < count; ++cell) {
                beds[cell] = GetTerrainHeightAt(xs[cell], zs[cell]);
            }
        }
    };
    const ChannelSampler sampler;
    for (const int resolution : {2, 4, 8, 16, 32}) {
        SCOPED_TRACE(resolution);
        std::vector<std::int32_t> depths(static_cast<std::size_t>(resolution * resolution));
        const int previous_water_queries = sampler.water_queries;
        const int previous_terrain_queries = sampler.terrain_queries;
        ASSERT_TRUE(ComputeConservativeWaterSeedDepths(depths, {-1, 0, -1}, resolution, sampler));
        EXPECT_EQ(sampler.water_queries - previous_water_queries, 256);
        EXPECT_EQ(sampler.terrain_queries - previous_terrain_queries, 256);
        const auto sum = std::accumulate(depths.begin(), depths.end(), std::int64_t{0});
        // Compare in quarter-mm*m^2 units, including regional's 0.5 m grid.
        const std::int64_t area_quarters = 1024 / (resolution * resolution);
        EXPECT_LE(std::abs(sum * area_quarters - 1001 * 4), area_quarters / 2);
        EXPECT_GT(depths.front(), 0);
        EXPECT_EQ(depths.back(), 0);
    }
    // A cell-centre probe on Medium misses this entire 1 m channel.
    EXPECT_EQ(sampler.WaterLevelAt(-15.0f, -15.0f), 200.0f);
}

TEST(WaterSeedInputs, RiverShapesConserveCanonicalVolumeThrough64CellsPerSide) {
    struct RiverSampler {
        int shape;
        float WaterLevelAt(float x, float z) const {
            const int column = static_cast<int>(x + 16.0f);
            const int row = static_cast<int>(z + 16.0f);
            bool wet = false;
            switch (shape) {
                case 0:
                    wet = column == 7 || column == 8;
                    break;
                case 1:
                    wet = std::abs(column - row) <= 1;
                    break;
                case 2:
                    wet = column == 0 || row == 15; // Channel touches two chunk edges.
                    break;
                default:
                    wet = column == (row / 4) * 3;
                    break;
            }
            return wet ? static_cast<float>(1001 + row * 37) / 1000.0f : 0.0f;
        }
        float GetTerrainHeightAt(float x, float) const {
            // Include standing sea/lake water alongside each channel.
            return x < -12.0f ? -0.125f : 0.0f;
        }
        void ComputeShapedHeightsAtPositions(const float* xs,
                                             const float* zs,
                                             std::size_t count,
                                             float* beds) const {
            for (std::size_t cell = 0; cell < count; ++cell) {
                beds[cell] = GetTerrainHeightAt(xs[cell], zs[cell]);
            }
        }
    };
    for (const int shape : {0, 1, 2, 3}) {
        SCOPED_TRACE(shape);
        const RiverSampler sampler{shape};
        std::int64_t canonical_volume = 0;
        for (int z = 0; z < 16; ++z) {
            for (int x = 0; x < 16; ++x) {
                const float wx = -15.5f + static_cast<float>(x);
                const float wz = -15.5f + static_cast<float>(z);
                canonical_volume += static_cast<std::int32_t>(
                    std::round(static_cast<double>(sampler.WaterLevelAt(wx, wz) -
                                                   sampler.GetTerrainHeightAt(wx, wz)) *
                               1000.0));
            }
        }
        ASSERT_GT(canonical_volume, 0);
        for (const int resolution : {8, 16, 32, 64}) {
            SCOPED_TRACE(resolution);
            std::vector<std::int32_t> depths(static_cast<std::size_t>(resolution * resolution), -1);
            ASSERT_TRUE(
                ComputeConservativeWaterSeedDepths(depths, {-1, 0, -1}, resolution, sampler));
            const auto sum = std::accumulate(depths.begin(), depths.end(), std::int64_t{0});
            // Sixteenth-mm*m^2 units represent even the 0.25 m grid exactly.
            const std::int64_t area = 4096 / (resolution * resolution);
            EXPECT_LE(std::abs(sum * area - canonical_volume * 16), area / 2);
            EXPECT_TRUE(std::all_of(depths.begin(), depths.end(), [](auto d) { return d >= 0; }));
        }
    }
}

TEST(WaterSeedInputs, CanonicalSeedRejectsInvalidExtentWithoutQueriesOrWrites) {
    struct RefusingSampler {
        float WaterLevelAt(float, float) const {
            ADD_FAILURE() << "invalid extent must be refused before sampling";
            return 0;
        }
        float GetTerrainHeightAt(float, float) const {
            ADD_FAILURE() << "invalid extent must be refused before sampling";
            return 0;
        }
        void
        ComputeShapedHeightsAtPositions(const float*, const float*, std::size_t, float*) const {
            ADD_FAILURE() << "invalid extent must be refused before sampling";
        }
    };
    const RefusingSampler sampler;
    const std::vector<float> heightmap(17u * 17u, 1.0f);
    for (const int resolution : {std::numeric_limits<int>::min(),
                                 -1,
                                 0,
                                 1,
                                 3,
                                 17,
                                 33,
                                 65,
                                 128,
                                 std::numeric_limits<int>::max()}) {
        std::array<std::int32_t, 64> depths;
        depths.fill(42);
        EXPECT_FALSE(ComputeConservativeWaterSeedDepths(depths, {0, 0, 0}, resolution, sampler));
        EXPECT_TRUE(
            std::all_of(depths.begin(), depths.end(), [](auto value) { return value == 42; }));
        std::array<float, 64> terrain;
        terrain.fill(42.0f);
        EXPECT_FALSE(SampleWaterSeedHeightmap(terrain, heightmap, resolution));
        EXPECT_EQ(terrain.front(), 42.0f);
        EXPECT_EQ(terrain.back(), 42.0f);
    }
    for (const std::size_t cells : {0u, 63u, 65u}) {
        std::vector<std::int32_t> depths(cells, 42);
        EXPECT_FALSE(ComputeConservativeWaterSeedDepths(depths, {0, 0, 0}, 8, sampler));
        EXPECT_EQ(depths, std::vector<std::int32_t>(cells, 42));
        std::vector<float> terrain(cells, 42.0f);
        EXPECT_FALSE(SampleWaterSeedHeightmap(terrain, heightmap, 8));
        EXPECT_EQ(terrain, std::vector<float>(cells, 42.0f));
    }
    for (const std::size_t cells : {0u, 1u, 288u, 290u}) {
        const std::vector<float> partial(cells, -1000.0f);
        std::array<float, 64> terrain;
        terrain.fill(42.0f);
        EXPECT_FALSE(SampleWaterSeedHeightmap(terrain, partial, 8));
        EXPECT_TRUE(std::all_of(terrain.begin(), terrain.end(), [](auto h) { return h == 42.0f; }));
    }
}

TEST(WaterSeedInputs, GeneratedRiverSeedsConservePhysicalVolumeAcrossSessionResolutions) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.rivers_enabled = true;
    params.river_frequency = 0.09f;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    WaterSystem water(nullptr, &world);
    for (const IVec3 coords : {IVec3(-1, 0, -1), IVec3(0), IVec3(3, 0, 2)}) {
        Chunk canonical(coords);
        water.SetSimResolution(16);
        water.InitializeGeneratedWater(canonical);
        const auto canonical_volume = std::accumulate(
            canonical.water_depth_mm.begin(), canonical.water_depth_mm.end(), std::int64_t{0});
        ASSERT_GT(canonical_volume, 0);
        for (const int resolution : {2, 4, 8}) {
            SCOPED_TRACE(resolution);
            Chunk seeded(coords);
            water.SetSimResolution(resolution);
            water.InitializeGeneratedWater(seeded);
            std::vector<std::int32_t> expected(seeded.water_depth_mm.size());
            ASSERT_TRUE(ResampleWaterDepths(canonical.water_depth_mm, 16, expected, resolution));
            EXPECT_EQ(seeded.water_depth_mm, expected);
            const auto volume = std::accumulate(
                seeded.water_depth_mm.begin(), seeded.water_depth_mm.end(), std::int64_t{0});
            const std::int64_t area = (16 / resolution) * (16 / resolution);
            EXPECT_LE(std::abs(volume * area - canonical_volume), area / 2);
        }
    }
}

TEST(WaterSeedInputs, CanonicalSeedQuantizationMatchesInlineBoundary) {
    struct ConstantSampler {
        float surface;
        float WaterLevelAt(float, float) const {
            return surface;
        }
        float GetTerrainHeightAt(float, float) const {
            return 0.0f;
        }
        void ComputeShapedHeightsAtPositions(const float* xs,
                                             const float* zs,
                                             std::size_t count,
                                             float* beds) const {
            for (std::size_t cell = 0; cell < count; ++cell) {
                beds[cell] = GetTerrainHeightAt(xs[cell], zs[cell]);
            }
        }
    };
    const std::array cases{
        std::pair{-std::numeric_limits<float>::infinity(), std::int32_t{0}},
        std::pair{-1.0f, std::int32_t{0}},
        std::pair{0.0f, std::int32_t{0}},
        std::pair{0.001f, std::int32_t{1}},
        std::pair{std::numeric_limits<float>::max(), std::numeric_limits<std::int32_t>::max()},
        std::pair{std::numeric_limits<float>::infinity(), std::numeric_limits<std::int32_t>::max()},
        std::pair{std::numeric_limits<float>::quiet_NaN(), std::int32_t{0}}};
    for (const auto& [surface, expected] : cases) {
        const ConstantSampler sampler{surface};
        std::array<std::int32_t, 64> depths{};
        ASSERT_TRUE(ComputeConservativeWaterSeedDepths(depths, {0, 0, 0}, 8, sampler));
        for (const auto depth : depths) {
            EXPECT_EQ(depth, expected);
        }
    }
}

TEST(WaterSeedInputs, RiverConservationPreservesSuppliedEditedBeds) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    WaterSystem water(nullptr, &world);
    for (const int resolution : {8, 16}) {
        water.SetSimResolution(resolution);
        for (const float bed : {-100.0f, 10000.0f}) {
            Chunk chunk({0, 0, 0});
            chunk.mark_sdf_loaded_or_edited();
            const std::vector<float> terrain(static_cast<std::size_t>(resolution * resolution),
                                             bed);
            water.InitializeGeneratedWater(chunk, terrain);
            for (int z = 0; z < resolution; ++z) {
                for (int x = 0; x < resolution; ++x) {
                    const float wx =
                        (static_cast<float>(x) + 0.5f) * (16.0f / static_cast<float>(resolution));
                    const float wz =
                        (static_cast<float>(z) + 0.5f) * (16.0f / static_cast<float>(resolution));
                    const auto expected = std::max<std::int32_t>(
                        0,
                        static_cast<std::int32_t>(std::round(
                            static_cast<double>(world.WaterLevelAt(wx, wz) - bed) * 1000.0)));
                    const auto cell = static_cast<std::size_t>(z * resolution + x);
                    EXPECT_EQ(chunk.water_depth_mm[cell], expected);
                    EXPECT_EQ(chunk.water_bed_mm[cell], static_cast<std::int32_t>(bed * 1000.0f));
                }
            }
        }
    }
}

TEST(WaterSeedInputs, RiverConservationSkipsEditedOwnersWithCompleteOrPartialHeightmaps) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.rivers_enabled = true;
    params.river_frequency = 0.09f;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    WaterSystem water(nullptr, &world);
    for (const int resolution : {2, 4, 8, 16}) {
        SCOPED_TRACE(resolution);
        water.SetSimResolution(resolution);
        for (const std::size_t heightmap_size : {0u, 1u, 288u, 289u, 290u}) {
            SCOPED_TRACE(heightmap_size);
            Chunk chunk({0, 0, 0});
            chunk.mark_sdf_loaded_or_edited();
            chunk.current_lod.store(2);
            chunk.heightmap_data.assign(heightmap_size, 10000.0f);
            if (heightmap_size == 289u) {
                for (int z = 0; z < 17; ++z) {
                    for (int x = 0; x < 17; ++x) {
                        chunk.heightmap_data[static_cast<std::size_t>(z * 17 + x)] +=
                            static_cast<float>(x) * 0.25f + static_cast<float>(z) * 0.5f;
                    }
                }
            }
            // A partial explicit bed cannot conceal a complete edited heightmap.
            const std::vector<float> partial(static_cast<std::size_t>(resolution * resolution - 1),
                                             -10000.0f);
            water.InitializeGeneratedWater(chunk, partial);
            for (int z = 0; z < resolution; ++z) {
                for (int x = 0; x < resolution; ++x) {
                    const float wx =
                        (static_cast<float>(x) + 0.5f) * (16.0f / static_cast<float>(resolution));
                    const float wz =
                        (static_cast<float>(z) + 0.5f) * (16.0f / static_cast<float>(resolution));
                    const float bed = heightmap_size == 289u ? 10000.0f + wx * 0.25f + wz * 0.5f
                                                             : world.GetTerrainHeightAt(wx, wz);
                    const auto cell = static_cast<std::size_t>(z * resolution + x);
                    const auto expected = std::max<std::int32_t>(
                        0,
                        static_cast<std::int32_t>(std::round(
                            static_cast<double>(world.WaterLevelAt(wx, wz) - bed) * 1000.0)));
                    EXPECT_EQ(chunk.water_bed_mm[cell],
                              static_cast<std::int32_t>(std::round(bed * 1000.0f)));
                    EXPECT_EQ(chunk.water_depth_mm[cell], expected);
                }
            }
        }
    }
}

TEST(WaterSeedInputs, ResolutionChangesConserveRepresentableVolumeInsteadOfDepthInterpolation) {
    for (const int source_resolution : {2, 4, 8, 16, 32}) {
        for (const int destination_resolution : {2, 4, 8, 16}) {
            SeedFixture fixture;
            auto& chunk = *fixture.chunks().begin()->second;
            const auto cells = static_cast<std::size_t>(source_resolution * source_resolution);
            chunk.has_water_sim.store(true);
            chunk.current_water_resolution.store(source_resolution);
            chunk.water_bed_mm.assign(cells, 1000);
            chunk.water_depth_mm.assign(cells, 0);
            chunk.water_depth_mm[0] = 1024;
            fixture.water().SetSimResolution(destination_resolution);
            fixture.water().MigrateChunksToSimResolution(fixture.chunks());
            const auto sum = std::accumulate(
                chunk.water_depth_mm.begin(), chunk.water_depth_mm.end(), std::int64_t{0});
            EXPECT_EQ(sum * source_resolution * source_resolution,
                      1024 * destination_resolution * destination_resolution);
        }
    }
    // Invalid/partial grids refuse before modifying any output storage.
    const std::array<std::int32_t, 4> source{1, -1, 2, 3};
    std::array<std::int32_t, 16> output{};
    output.fill(123);
    const auto unchanged = output;
    for (const int resolution : {0, 1, 3, 64, std::numeric_limits<int>::max()}) {
        EXPECT_FALSE(ResampleWaterDepths(source, resolution, output, 4));
        EXPECT_FALSE(ResampleWaterDepths(source, 2, output, resolution));
        EXPECT_EQ(output, unchanged);
    }
    EXPECT_FALSE(ResampleWaterDepths(source, 2, std::span(output).first(15), 4));
    EXPECT_FALSE(ResampleWaterDepths(std::span(source).first(3), 2, output, 4));
    EXPECT_FALSE(ResampleWaterDepths({}, 2, output, 4));
    EXPECT_EQ(output, unchanged);
    ASSERT_TRUE(ResampleWaterDepths(source, 2, output, 4));
    EXPECT_EQ(std::accumulate(output.begin(), output.end(), 0), 24);
}

} // namespace

namespace {
struct ColumnFixture {
    SHIELD_WorldSystem world{nullptr, nullptr, SeedParams(), 777};
    WaterSystem water{nullptr, &world};

    ColumnFixture() {
        world.SetWaterSystem(&water);
        world.set_durable_residency(true);
    }

    std::shared_ptr<Chunk> saved_column(const IVec3& coords = IVec3(0)) {
        auto chunk = std::make_shared<Chunk>(coords);
        world.GenerateChunkData(*chunk);
        water.InitializeGeneratedWater(*chunk);
        chunk->set_water_authority();
        chunk->set_state(ChunkState::Idle);
        return chunk;
    }
};

TEST(WaterSeedInputs, CommittedLoadingColumnsSettleBeforeAdmissionAcrossCacheStates) {
    for (int cache = 0; cache < 4; ++cache) {
        for (const auto state : {ChunkState::Loading, ChunkState::Idle, ChunkState::Ready}) {
            SCOPED_TRACE(::testing::Message() << cache << ',' << static_cast<int>(state));
            ColumnFixture fixture;
            auto saved = fixture.saved_column();
            saved->set_state(state);
            const auto depths = saved->water_depth_mm;
            const auto beds = saved->water_bed_mm;
            const auto flux = saved->water_edge_flux;
            if (cache != 0) {
                const auto placeholder = std::make_shared<Chunk>(IVec3(0));
                ASSERT_TRUE(fixture.world.adopt_streamed_chunk(placeholder));
                placeholder->set_state(cache == 1   ? ChunkState::Loading
                                       : cache == 2 ? ChunkState::Idle
                                                    : ChunkState::Ready);
            }
            fixture.world.remember_durable_chunks({IVec3(0)});
            int reads = 0;
            fixture.world.set_durable_chunk_loader(
                [&](const IVec3&) {
                    ++reads;
                    return saved;
                },
                {});
            const auto inspected = fixture.world.inspect_water_column(IVec3(0));
            ASSERT_EQ(inspected, saved);
            EXPECT_EQ(inspected->get_state(),
                      state == ChunkState::Loading ? ChunkState::Idle : state);
            const auto admitted = fixture.world.resolve_water_column(IVec3(0));
            ASSERT_EQ(admitted, saved);
            const auto reads_after_admission = reads;
            EXPECT_EQ(fixture.world.inspect_water_column(IVec3(0)), admitted);
            EXPECT_EQ(fixture.world.resolve_water_column(IVec3(0)), admitted);
            EXPECT_EQ(reads, reads_after_admission);
            EXPECT_NE(admitted->get_state(), ChunkState::Loading);
            EXPECT_EQ(admitted->water_depth_mm, depths);
            EXPECT_EQ(admitted->water_bed_mm, beds);
            EXPECT_EQ(admitted->water_edge_flux, flux);
            EXPECT_FALSE(fixture.world.durable_read_failed());
            EXPECT_EQ(fixture.world.water_columns_generated(), 0u);
        }
    }
}

TEST(WaterSeedInputs, CanonicalColumnsIgnoreRendererWaterLodAndLoadingStorage) {
    for (int cache_kind = 0; cache_kind < 5; ++cache_kind) {
        SCOPED_TRACE(cache_kind);
        ColumnFixture absent, cached;
        auto renderer = std::make_shared<Chunk>(IVec3(0));
        if (cache_kind != 0) {
            cached.world.GenerateChunkData(*renderer, cache_kind == 1 ? 4 : 1);
        }
        if (cache_kind == 2) {
            cached.water.InitializeGeneratedWater(*renderer);
        }
        if (cache_kind == 3) {
            renderer->water_depth_mm.push_back(1234);
            renderer->is_water_sleeping.store(true);
        }
        ASSERT_TRUE(cached.world.adopt_streamed_chunk(renderer));
        // Funding precedes resolution. A reserved renderer handle has not yet
        // been admitted and must still pass the normal loading/cache checks.
        const std::array reserved{renderer->get_id()};
        ASSERT_TRUE(cached.world.reserve_water_columns(reserved));
        if (cache_kind == 0) {
            renderer->set_state(ChunkState::Loading);
            auto unpublished = std::make_shared<HighWaterSeedInputs>();
            unpublished->terrain.fill(10000.0f);
            renderer->stage_water_seed_inputs(unpublished);
        }
        if (cache_kind == 0) {
            // A bare Loading placeholder is neither read nor treated as authority.
            EXPECT_EQ(cached.world.inspect_water_column({0, 0, 0}), nullptr);
            EXPECT_EQ(cached.world.water_columns_generated(), 0u);
        }
        const auto first = absent.world.resolve_water_column({0, 0, 0});
        const auto second = cached.world.resolve_water_column({0, 0, 0});
        ASSERT_NE(first, nullptr);
        ASSERT_NE(second, nullptr);
        EXPECT_TRUE(first->same_water_state(*second));
        EXPECT_EQ(first->sdf_data, second->sdf_data);
        EXPECT_EQ(first->heightmap_data, second->heightmap_data);
        EXPECT_EQ(first->material_data, second->material_data);
        EXPECT_FALSE(second->has_water_sim.load());
        EXPECT_FALSE(second->needs_authority());
        EXPECT_TRUE(second->water_depth_mm.empty());
        EXPECT_EQ(second == renderer, cache_kind == 4);
        EXPECT_EQ(cached.world.water_columns_generated(), cache_kind == 4 ? 0u : 1u);
        if (cache_kind == 0) {
            // Generation supersedes the placeholder without touching worker storage.
            EXPECT_EQ(cached.world.find_streamed_chunk({0, 0, 0}), second);
            EXPECT_EQ(renderer->get_state(), ChunkState::Loading);
            EXPECT_TRUE(renderer->sdf_data.empty());
        }
        EXPECT_EQ(cached.world.resolve_water_column({0, 0, 0}), second);
        EXPECT_EQ(absent.world.resolve_water_column({0, 0, 0}), first);
        EXPECT_EQ(absent.world.water_columns_generated(), 1u);
        EXPECT_EQ(absent.world.inspect_water_column({0, 0, 0}), first);
        cached.world.clear_world(nullptr);
        EXPECT_EQ(cached.world.water_columns_generated(), 0u);
    }
}

TEST(WaterSeedInputs, CanonicalColumnValidationAndParkingPressurePreserveOwners) {
    ColumnFixture fixture;
    for (const auto coords : {IVec3(0, 1, 0),
                              IVec3(Chunk::kPackedMinXz - 1, 0, 0),
                              IVec3(Chunk::kPackedMaxXz + 1, 0, 0),
                              IVec3(0, 0, Chunk::kPackedMinXz - 1),
                              IVec3(0, 0, Chunk::kPackedMaxXz + 1)}) {
        EXPECT_THROW(fixture.world.resolve_water_column(coords), std::invalid_argument);
        EXPECT_THROW(fixture.world.inspect_water_column(coords), std::invalid_argument);
    }
    fixture.world.SetWaterSystem(nullptr);
    EXPECT_THROW(fixture.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
    fixture.world.SetWaterSystem(&fixture.water);
    fixture.world.set_durable_residency(false);
    EXPECT_THROW(fixture.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
    fixture.world.set_durable_residency(true);
    EXPECT_EQ(fixture.world.water_columns_generated(), 0u);
    fixture.world.set_parked_bytes_limit(1);
    for (int retry = 0; retry < 3; ++retry) {
        EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), nullptr);
        EXPECT_EQ(fixture.world.water_columns_generated(), 0u);
    }
    EXPECT_TRUE(fixture.world.persistence_save_requested());
    EXPECT_EQ(fixture.world.parking_status().parked_bytes, 0u);
    EXPECT_TRUE(fixture.world.snapshot_authoritative_chunks().empty());
    fixture.world.set_parked_bytes_limit(0);
    const auto owner = fixture.world.resolve_water_column({0, 0, 0});
    ASSERT_NE(owner, nullptr);
    const auto parked_bytes = fixture.world.parking_status().parked_bytes;
    fixture.world.set_parked_bytes_limit(parked_bytes);
    for (int retry = 0; retry < 3; ++retry) {
        EXPECT_EQ(fixture.world.resolve_water_column({1, 0, 0}), nullptr);
        EXPECT_EQ(fixture.world.water_columns_generated(), 1u);
    }
    EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), owner);
    EXPECT_EQ(fixture.world.parking_status().parked_bytes, parked_bytes);
    EXPECT_EQ(fixture.world.parking_status().parked_count, 1u);
}

void ExpectRefusedColumnAuthority(int damage) {
    SCOPED_TRACE(damage);
    ColumnFixture fixture;
    const auto chunk = fixture.saved_column();
    switch (damage) {
        case 0:
            chunk->water_edge_flux.clear();
            break;
        case 1:
            chunk->water_depth_mm.pop_back();
            break;
        case 2:
            chunk->water_bed_mm.clear();
            break;
        case 3:
            chunk->water_level_data.clear();
            break;
        case 4:
            chunk->water_flow_data.clear();
            break;
        case 5:
            chunk->current_water_resolution.store(3);
            break;
        case 6:
            chunk->ticks_below_threshold = -1;
            break;
        case 7:
            chunk->water_depth_mm.front() = -1;
            break;
        case 8:
            chunk->water_sim_terrain_height.front() = std::numeric_limits<float>::infinity();
            break;
        case 9:
            chunk->water_level_data.front() = std::numeric_limits<float>::quiet_NaN();
            break;
    }
    ASSERT_TRUE(fixture.world.adopt_streamed_chunk(chunk));
    const auto before = Persistence::SerializeChunkAuthoritySnapshotJson(*chunk);
    EXPECT_THROW(fixture.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
    EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*chunk), before);
    EXPECT_EQ(fixture.world.find_streamed_chunk({0, 0, 0}), chunk);
    EXPECT_EQ(fixture.world.water_columns_generated(), 0u);
}

void ExpectRefusedPendingColumn(int pending) {
    SCOPED_TRACE(pending);
    ColumnFixture legacy;
    auto terrain = std::make_shared<Chunk>(IVec3(0));
    legacy.world.GenerateChunkData(*terrain);
    if (pending == 0) {
        terrain->mark_sdf_loaded_or_edited();
    } else {
        legacy.water.InitializeGeneratedWater(*terrain);
        terrain->mark_water_state_dirty();
        if (pending == 2) {
            terrain->clear_water_state_dirty();
        }
    }
    ASSERT_TRUE(legacy.world.adopt_streamed_chunk(terrain));
    const auto before = Persistence::SerializeChunkAuthoritySnapshotJson(*terrain);
    EXPECT_THROW(legacy.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
    EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*terrain), before);
    EXPECT_EQ(legacy.world.find_streamed_chunk({0, 0, 0}), terrain);
    EXPECT_EQ(terrain->has_water_sim.load(), pending != 0);
    EXPECT_EQ(terrain->is_water_state_dirty(), pending == 1);
    EXPECT_EQ(terrain->water_revision(), pending == 0 ? 0u : 1u);
    EXPECT_EQ(legacy.world.water_columns_generated(), 0u);
}

TEST(WaterSeedInputs, CanonicalColumnsRefuseIncompleteAndLegacyAuthorityWithoutMutation) {
    // Sweep integer grids, mirrors, resolution and persisted bookkeeping.
    for (int damage = 0; damage < 10; ++damage) {
        ExpectRefusedColumnAuthority(damage);
    }
    for (int pending = 0; pending < 3; ++pending) {
        ExpectRefusedPendingColumn(pending);
    }
}

void ExpectCanonicalDurableColumn(int cache_kind, int failure) {
    SCOPED_TRACE(cache_kind);
    SCOPED_TRACE(failure);
    ColumnFixture fixture;
    std::shared_ptr<Chunk> cache;
    if (cache_kind != 0) {
        cache = std::make_shared<Chunk>(IVec3(0));
        if (cache_kind == 2) {
            fixture.world.GenerateChunkData(*cache);
            fixture.water.InitializeGeneratedWater(*cache);
        }
        ASSERT_TRUE(fixture.world.adopt_streamed_chunk(cache));
        cache->set_state(cache_kind == 1 ? ChunkState::Loading : ChunkState::Idle);
    }
    auto saved = fixture.saved_column(failure == 3 ? IVec3(1, 0, 0) : IVec3(0));
    if (failure == 4) {
        saved->sdf_data.clear();
        saved->heightmap_data.clear();
    }
    if (failure == 5) {
        saved->water_edge_flux.clear();
    }
    if (failure == 6) {
        saved->clear_water_data();
        saved->mark_sdf_loaded_or_edited();
    }
    if (failure == 7) {
        saved->water_bed_mm.pop_back();
    }
    const auto before = Persistence::SerializeChunkAuthoritySnapshotJson(*saved);
    int reads = 0;
    fixture.world.set_durable_chunk_loader(
        [&](const IVec3&) -> std::shared_ptr<Chunk> {
            ++reads;
            if (failure == 1) {
                return nullptr;
            }
            if (failure == 2) {
                throw std::runtime_error("unreadable committed column");
            }
            return saved;
        },
        {});
    fixture.world.remember_durable_chunks({IVec3(0)});
    // A bare Loading placeholder carries no authority: committed data supersedes
    // it exactly as if the column were absent, and its storage is never read.
    // A water-only committed column (failure 4) with complete authority is a
    // valid durable read, as legacy migration writes water-only Y=0 owners.
    if (failure != 0 && failure != 4) {
        EXPECT_THROW(fixture.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
        if (failure < 5) {
            EXPECT_THROW(fixture.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
        }
        EXPECT_EQ(fixture.world.find_streamed_chunk({0, 0, 0}), cache);
        EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*saved), before);
        EXPECT_EQ(fixture.world.durable_read_failed(), failure < 5);
        EXPECT_EQ(fixture.world.parking_status().parked_count, 0u);
    } else {
        EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), saved);
        EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), saved);
        EXPECT_EQ(fixture.world.find_authoritative_chunk({0, 0, 0}), saved);
        EXPECT_EQ(fixture.world.parking_status().parked_count, cache ? 0u : 1u);
        EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*saved), before);
    }
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(fixture.world.water_columns_generated(), 0u);
    if (cache_kind == 1) {
        EXPECT_EQ(cache->get_state(), ChunkState::Loading);
        EXPECT_TRUE(cache->sdf_data.empty());
    }
}

TEST(WaterSeedInputs, CanonicalDurableColumnsSupersedeCachesAndFailedReadsNeverRegenerate) {
    for (int cache_kind = 0; cache_kind < 3; ++cache_kind) {
        for (int failure = 0; failure < 8; ++failure) {
            ExpectCanonicalDurableColumn(cache_kind, failure);
        }
    }
}

TEST(WaterSeedInputs, FreshCommittedDecodesNeverReplaceAdmittedUnclaimedHandles) {
    for (const bool live : {false, true}) {
        for (const bool committed : {false, true}) {
            SCOPED_TRACE(live);
            SCOPED_TRACE(committed);
            ColumnFixture fixture;
            // A real codec produces a different handle on every read. This state
            // deliberately has no simulation authority to stand in for admission.
            auto saved = fixture.saved_column();
            saved->clear_water_data();
            const auto bytes = Persistence::SerializeChunkAuthoritySnapshotJson(*saved);
            int reads = 0;
            fixture.world.set_durable_chunk_loader(
                [&](const IVec3& coords) {
                    ++reads;
                    WorldStreamingState decoded;
                    std::vector<std::string> errors;
                    if (!Persistence::LoadWorldStreamingStateSnapshotJson(bytes, decoded, errors)) {
                        throw std::runtime_error("committed column decode failed");
                    }
                    return decoded.find_chunk(coords);
                },
                {});
            if (committed) {
                fixture.world.remember_durable_chunks({IVec3(0)});
            }
            const auto first = fixture.world.resolve_water_column({0, 0, 0});
            ASSERT_NE(first, nullptr);
            ASSERT_FALSE(first->needs_authority());
            if (live) {
                ASSERT_TRUE(fixture.world.unpark_chunk(first->get_id()));
            }
            // A save may publish a committed record after admission too.
            fixture.world.remember_durable_chunks({IVec3(0)});
            for (int repeat = 0; repeat < 3; ++repeat) {
                EXPECT_EQ(fixture.world.inspect_water_column({0, 0, 0}), first);
                EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), first);
                EXPECT_EQ(fixture.world.find_authoritative_chunk({0, 0, 0}), first);
            }
            EXPECT_EQ(reads, committed ? 1 : 0);
            EXPECT_FALSE(first->has_water_sim.load());
            EXPECT_FALSE(first->needs_authority());
            EXPECT_EQ(fixture.world.water_columns_generated(), committed ? 0u : 1u);
            const std::array candidates{first};
            fixture.world.discard_unclaimed_water_columns(candidates);
            const auto next = fixture.world.resolve_water_column({0, 0, 0});
            ASSERT_NE(next, nullptr);
            if (live) {
                // Cleanup releases only parked candidates: the live handle stays canonical.
                EXPECT_EQ(next, first);
                EXPECT_EQ(fixture.world.inspect_water_column({0, 0, 0}), first);
                EXPECT_EQ(fixture.world.find_authoritative_chunk({0, 0, 0}), first);
                EXPECT_EQ(reads, committed ? 1 : 0);
            } else {
                EXPECT_NE(next, first); // explicit parked retirement permits a new decode
                EXPECT_EQ(reads, committed ? 2 : 1);
            }
        }
    }
}

TEST(WaterSeedInputs, CleanupPreservesInitializedAdmissionUntilAuthorityIsPublished) {
    for (const bool live : {false, true}) {
        ColumnFixture fixture;
        const auto owner = fixture.world.resolve_water_column({0, 0, 0});
        ASSERT_NE(owner, nullptr);
        fixture.water.InitializeGeneratedWater(*owner);
        ASSERT_FALSE(owner->needs_authority());
        if (live) {
            ASSERT_TRUE(fixture.world.unpark_chunk(owner->get_id()));
        }
        fixture.world.remember_durable_chunks({IVec3(0)});
        int reads = 0;
        fixture.world.set_durable_chunk_loader(
            [&](const IVec3&) {
                ++reads;
                return fixture.saved_column();
            },
            {});
        const std::array candidates{owner};
        fixture.world.discard_unclaimed_water_columns(candidates);
        EXPECT_EQ(fixture.world.inspect_water_column({0, 0, 0}), owner);
        EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), owner);
        EXPECT_EQ(reads, 0);
    }
}

TEST(WaterSeedInputs, CommittedSaveReleasesCapacityWithoutRetiringAdmittedHandles) {
    for (const bool live : {false, true}) {
        SCOPED_TRACE(live);
        ColumnFixture fixture;
        fixture.world.set_parked_bytes_limit(SHIELD_WorldSystem::kWaterColumnReservationBytes);
        const auto owner = fixture.world.resolve_water_column({0, 0, 0});
        ASSERT_NE(owner, nullptr);
        if (live) {
            ASSERT_TRUE(fixture.world.unpark_chunk(owner->get_id()));
        }
        int reads = 0;
        fixture.world.set_durable_chunk_loader(
            [&](const IVec3&) {
                ++reads;
                return fixture.saved_column();
            },
            {});
        fixture.world.remember_durable_chunks({IVec3(0)});
        owner->clear_voxel_data_dirty();
        owner->clear_water_state_dirty();
        fixture.world.note_persistence_outcome(true);
        const std::array next{Chunk::calculate_id({1, 0, 0})};
        ASSERT_TRUE(fixture.world.reserve_water_columns(next));
        EXPECT_EQ(fixture.world.inspect_water_column({0, 0, 0}), owner);
        fixture.world.discard_unclaimed_water_columns({}, next);
        EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), owner);
        EXPECT_EQ(reads, 0);
        EXPECT_EQ(fixture.world.water_columns_generated(), 1u);
    }
}

TEST(WaterSeedInputs, LoadingAdmittedAndPublishedHandlesRefuseWithoutReadingStorage) {
    for (const bool published : {false, true}) {
        for (const bool live : {false, true}) {
            ColumnFixture fixture;
            const auto owner = fixture.world.resolve_water_column({0, 0, 0});
            ASSERT_NE(owner, nullptr);
            if (published) {
                fixture.water.InitializeGeneratedWater(*owner);
                owner->set_water_authority();
            }
            if (live) {
                ASSERT_TRUE(fixture.world.unpark_chunk(owner->get_id()));
            }
            owner->set_state(ChunkState::Loading);
            fixture.world.remember_durable_chunks({IVec3(0)});
            int reads = 0;
            fixture.world.set_durable_chunk_loader(
                [&](const IVec3&) {
                    ++reads;
                    return fixture.saved_column();
                },
                {});
            const auto before = Persistence::SerializeChunkAuthoritySnapshotJson(*owner);
            const auto parked_bytes = fixture.world.parking_status().parked_bytes;
            EXPECT_THROW(fixture.world.inspect_water_column({0, 0, 0}), std::invalid_argument);
            EXPECT_THROW(fixture.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
            const std::array candidates{owner};
            fixture.world.discard_unclaimed_water_columns(candidates);
            EXPECT_EQ(reads, 0);
            EXPECT_EQ(fixture.world.parking_status().parked_bytes, parked_bytes);
            EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*owner), before);
            EXPECT_EQ(fixture.world.find_authoritative_chunk({0, 0, 0}), owner);
            owner->set_state(ChunkState::Idle);
            EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), owner);
            EXPECT_EQ(reads, 0);
        }
    }
}

TEST(WaterSeedInputs, AdmissionCapRefusesBeforeGenerationAndCleanupReleasesParkedCapacity) {
    constexpr auto cap = Systems::RegionalWater::kMaxSimulationColumns;
    constexpr auto cap_coord = static_cast<int>(cap);
    ColumnFixture fixture;
    std::vector<std::shared_ptr<Chunk>> candidates;
    candidates.reserve(cap);
    // Full pristine live caches plus one generated parked admission exercise the
    // kMaxSimulationColumns cap while generating terrain only twice. At most
    // kMaxSimulationColumns fixed 17^3 lattices are retained.
    for (int x = 0; x < cap_coord - 1; ++x) {
        auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
        chunk->sdf_data.resize(17u * 17u * 17u);
        chunk->heightmap_data.resize(17u * 17u);
        chunk->set_state(ChunkState::Idle);
        ASSERT_TRUE(fixture.world.adopt_streamed_chunk(chunk));
        ASSERT_EQ(fixture.world.resolve_water_column(chunk->get_coords()), chunk);
        candidates.push_back(chunk);
    }
    const auto parked = fixture.world.resolve_water_column({cap_coord - 1, 0, 0});
    ASSERT_NE(parked, nullptr);
    ASSERT_EQ(fixture.world.parking_status().parked_count, 1u);
    candidates.push_back(parked);
    EXPECT_THROW(fixture.world.resolve_water_column({cap_coord, 0, 0}), std::invalid_argument);
    EXPECT_EQ(fixture.world.water_columns_generated(), 1u);
    EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), candidates.front());
    const std::array stale{std::make_shared<Chunk>(IVec3(0)), std::shared_ptr<Chunk>{}};
    fixture.world.discard_unclaimed_water_columns(stale);
    EXPECT_THROW(fixture.world.resolve_water_column({cap_coord, 0, 0}), std::invalid_argument);
    // The admission-cap exception must roll back only its own reservation.
    fixture.world.set_parked_bytes_limit((cap + 1) *
                                         SHIELD_WorldSystem::kWaterColumnReservationBytes);
    const std::array last_slot{Chunk::calculate_id({cap_coord + 1, 0, 0})};
    ASSERT_TRUE(fixture.world.reserve_water_columns(last_slot));
    // Funding generates nothing: only the earlier parked admission was generated.
    EXPECT_EQ(fixture.world.water_columns_generated(), 1u);
    fixture.world.discard_unclaimed_water_columns({}, last_slot);
    fixture.world.discard_unclaimed_water_columns(candidates);
    // Only the parked candidate is released; live admissions keep their handles.
    EXPECT_EQ(fixture.world.parking_status().parked_count, 0u);
    EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), candidates.front());
    EXPECT_NE(fixture.world.resolve_water_column({cap_coord, 0, 0}), nullptr);
    EXPECT_EQ(fixture.world.water_columns_generated(), 2u);
    EXPECT_THROW(fixture.world.resolve_water_column({cap_coord + 1, 0, 0}), std::invalid_argument);
    fixture.world.clear_world(nullptr);
    EXPECT_NE(fixture.world.resolve_water_column({0, 0, 0}), nullptr);
}

TEST(WaterSeedInputs, DormantOwnershipAcceptsEveryPersistedGridShapeWithoutSeeding) {
    ColumnFixture producer;
    const auto saved = producer.saved_column();
    saved->has_water_sim.store(false);
    for (const int resolution : {0, 2, 4, 8, 16, 32}) {
        for (int shape = 0; shape < 6; ++shape) {
            SCOPED_TRACE(resolution);
            SCOPED_TRACE(shape);
            saved->current_water_resolution.store(resolution);
            saved->water_depth_mm.clear();
            saved->water_bed_mm.clear();
            saved->water_edge_flux.clear();
            saved->water_level_data.clear();
            saved->water_flow_data.clear();
            saved->water_sim_terrain_height.clear();
            saved->water_rest_level.clear();
            if (shape != 0) {
                // Persistence also stores partial initialization, but column
                // admission requires a coherent grid. Off retains any former
                // supported grid independently of its cleared resolution.
                constexpr std::array former_resolutions{2, 4, 8, 16, 32};
                const int grid = resolution == 0
                                     ? former_resolutions[static_cast<std::size_t>(shape - 1)]
                                     : resolution;
                const auto cells = static_cast<std::size_t>(grid * grid);
                saved->water_depth_mm.assign(cells, 123);
                saved->water_bed_mm.assign(cells, -100);
                saved->water_edge_flux.assign(2u * cells, 1);
                if (shape >= 2) {
                    saved->water_level_data.assign(cells, 1.0f);
                    saved->water_flow_data.assign(cells, Vec2(0.25f, -0.5f));
                    saved->water_sim_terrain_height.assign(cells, -1.0f);
                }
            }
            bool valid = false;
            const auto encoded = Persistence::SerializeChunkRecordPayloadJson(*saved, &valid);
            ASSERT_TRUE(valid);
            for (const auto& bytes :
                 {encoded, Persistence::SerializeChunkAuthoritySnapshotJson(*saved)}) {
                ColumnFixture fixture;
                WorldStreamingState decoded;
                std::vector<std::string> errors;
                ASSERT_TRUE(
                    Persistence::LoadWorldStreamingStateSnapshotJson(bytes, decoded, errors));
                const auto restored = decoded.find_chunk(IVec3(0));
                ASSERT_NE(restored, nullptr);
                ASSERT_TRUE(restored->has_water_authority());
                ASSERT_TRUE(fixture.world.adopt_streamed_chunk(restored));
                const auto before = Persistence::SerializeChunkAuthoritySnapshotJson(*restored);
                EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), restored);
                EXPECT_FALSE(restored->has_water_sim.load());
                EXPECT_TRUE(restored->has_water_authority());
                EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*restored), before);
                EXPECT_EQ(fixture.world.water_columns_generated(), 0u);
            }
        }
    }
}

TEST(WaterSeedInputs, DormantAndOffAuthorityRefusesMalformedPersistedWaterWithoutMutation) {
    for (const bool off : {false, true}) {
        for (int damage = 0; damage < 20; ++damage) {
            SCOPED_TRACE(off);
            SCOPED_TRACE(damage);
            ColumnFixture fixture;
            const auto chunk = fixture.saved_column();
            chunk->has_water_sim.store(false);
            chunk->current_water_resolution.store(off ? 0 : 8);
            switch (damage) {
                case 0:
                    chunk->current_water_resolution.store(-1);
                    break;
                case 1:
                    chunk->current_water_resolution.store(3);
                    break;
                case 2:
                    chunk->current_water_resolution.store(33);
                    break;
                case 3:
                    chunk->ticks_below_threshold = -1;
                    break;
                case 4:
                    chunk->max_water_delta_last_tick = std::numeric_limits<float>::infinity();
                    break;
                case 5:
                    chunk->water_depth_mm.resize(1025);
                    break;
                case 6:
                    chunk->water_bed_mm.resize(1025);
                    break;
                case 7:
                    chunk->water_edge_flux.resize(2049);
                    break;
                case 8:
                    chunk->water_level_data.resize(1025);
                    break;
                case 9:
                    chunk->water_flow_data.front().x = std::numeric_limits<float>::quiet_NaN();
                    break;
                case 10:
                    chunk->water_sim_terrain_height.front() =
                        std::numeric_limits<float>::infinity();
                    break;
                case 11:
                    chunk->water_bed_mm.pop_back();
                    break;
                case 12:
                    chunk->water_depth_mm.front() = -1;
                    break;
                case 13:
                    chunk->water_level_data = {1.0f, 2.0f};
                    break;
                case 14:
                    chunk->water_flow_data = {Vec2(0.25f, -0.5f)};
                    break;
                case 15:
                    chunk->water_sim_terrain_height = {-1.0f};
                    break;
                case 16:
                    chunk->water_depth_mm = {123};
                    chunk->water_bed_mm.clear();
                    chunk->water_edge_flux.clear();
                    break;
                case 17:
                    chunk->water_depth_mm = {123};
                    chunk->water_bed_mm.clear();
                    chunk->water_edge_flux = {2, -3};
                    break;
                case 18:
                    chunk->water_depth_mm.assign(off ? 2u : 1024u, 123);
                    chunk->water_bed_mm.assign(off ? 2u : 1024u, -100);
                    chunk->water_edge_flux.assign(off ? 4u : 2048u, 1);
                    chunk->water_level_data.clear();
                    chunk->water_flow_data.clear();
                    chunk->water_sim_terrain_height.clear();
                    chunk->water_rest_level.clear();
                    break;
                case 19:
                    chunk->water_rest_level.assign(64, std::numeric_limits<float>::infinity());
                    break;
            }
            ASSERT_TRUE(fixture.world.adopt_streamed_chunk(chunk));
            const auto before = Persistence::SerializeChunkAuthoritySnapshotJson(*chunk);
            EXPECT_THROW(fixture.world.resolve_water_column({0, 0, 0}), std::invalid_argument);
            EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*chunk), before);
            EXPECT_EQ(fixture.world.find_streamed_chunk({0, 0, 0}), chunk);
            EXPECT_EQ(fixture.world.water_columns_generated(), 0u);
        }
    }
}

TEST(WaterSeedInputs, PublishedWaterOwnersPrecedeCommittedCopies) {
    for (const bool live : {false, true}) {
        SCOPED_TRACE(live);
        ColumnFixture fixture;
        const auto owner = fixture.world.resolve_water_column({0, 0, 0});
        ASSERT_NE(owner, nullptr);
        fixture.water.InitializeGeneratedWater(*owner);
        owner->set_water_authority();
        if (live) {
            ASSERT_TRUE(fixture.world.unpark_chunk(owner->get_id()));
        }
        fixture.world.remember_durable_chunks({IVec3(0)});
        int reads = 0;
        fixture.world.set_durable_chunk_loader(
            [&](const IVec3&) -> std::shared_ptr<Chunk> {
                ++reads;
                throw std::runtime_error("superseded committed copy must not be read");
            },
            {});
        const auto before = Persistence::SerializeChunkAuthoritySnapshotJson(*owner);
        EXPECT_EQ(fixture.world.inspect_water_column({0, 0, 0}), owner);
        EXPECT_EQ(fixture.world.resolve_water_column({0, 0, 0}), owner);
        EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*owner), before);
        EXPECT_EQ(reads, 0);
        EXPECT_FALSE(fixture.world.durable_read_failed());
    }
}

void ExpectColumnRestorationParity(int saved_resolution, int session_resolution, int state) {
    SCOPED_TRACE(saved_resolution);
    SCOPED_TRACE(session_resolution);
    SCOPED_TRACE(state);
    ColumnFixture producer, streaming, cold;
    producer.water.SetSimResolution(saved_resolution);
    auto saved = producer.saved_column();
    if (state == 2) {
        saved->clear_water_data();
        saved->current_water_resolution.store(saved_resolution);
    } else if (state == 3) {
        saved->clear_water_data();
        producer.water.InitializeGeneratedWater(*saved);
        saved->has_water_sim.store(false);
        saved->set_water_authority();
    } else if (state == 4 || state == 5) {
        saved->current_water_resolution.store(0);
        saved->has_water_sim.store(state == 5);
        // Off keeps the complete former grid; short arrays are refusal inputs.
        const auto cells = saved->water_depth_mm.size();
        saved->water_depth_mm.assign(cells, 123);
        saved->water_depth_mm[1] = 456;
        saved->water_bed_mm.assign(cells, -321);
        saved->water_bed_mm[1] = -654;
        saved->water_edge_flux.assign(2u * cells, 1);
        saved->water_edge_flux[1] = -2;
        saved->water_edge_flux[2] = 3;
        saved->water_edge_flux[3] = -4;
        saved->water_level_data.assign(cells, 0.5f);
        saved->water_flow_data.assign(cells, Vec2(0.25f, -0.5f));
        saved->water_sim_terrain_height.assign(cells, -0.5f);
        saved->water_sim_terrain_height[1] = 1.0f;
    } else {
        saved->is_water_sleeping.store(state == 0);
        saved->ticks_below_threshold = state == 0 ? 120 : 7;
        saved->max_water_delta_last_tick = state == 0 ? 0.0f : 0.25f;
        for (std::size_t cell = 0; cell < saved->water_depth_mm.size(); ++cell) {
            saved->water_depth_mm[cell] = static_cast<std::int32_t>(cell) + 123;
            saved->water_bed_mm[cell] = static_cast<std::int32_t>(cell) - 321;
        }
    }
    if (state >= 3) {
        saved->is_water_sleeping.store(true);
        saved->ticks_below_threshold = 37;
        saved->max_water_delta_last_tick = 0.125f;
        saved->water_mesh_dirty_ticks = 9;
    }
    const auto bytes = Persistence::SerializeChunkAuthoritySnapshotJson(*saved);
    bool persistence_valid = false;
    Persistence::SerializeChunkRecordPayloadJson(*saved, &persistence_valid);
    ASSERT_TRUE(persistence_valid);
    WorldStreamingState left_saved, right_saved;
    for (auto* snapshot : {&left_saved, &right_saved}) {
        std::vector<std::string> errors;
        ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(bytes, *snapshot, errors));
        ASSERT_TRUE(errors.empty());
    }
    const auto left = left_saved.find_chunk(IVec3(0));
    const auto cold_saved = right_saved.find_chunk(IVec3(0));
    ASSERT_NE(left, nullptr);
    ASSERT_NE(cold_saved, nullptr);
    for (auto* fixture : {&streaming, &cold}) {
        fixture->water.SetSimResolution(session_resolution);
        fixture->world.remember_durable_chunks({IVec3(0)});
    }
    streaming.world.set_durable_chunk_loader([&](const IVec3&) { return left; }, {});
    cold.world.set_durable_chunk_loader([&](const IVec3&) { return cold_saved; }, {});
    ASSERT_TRUE(streaming.world.restore_authoritative_chunk({0, 0, 0}));
    ASSERT_FALSE(streaming.world.durable_read_failed());
    const auto right = cold.world.resolve_water_column({0, 0, 0});
    ASSERT_NE(right, nullptr);
    EXPECT_EQ(right, cold_saved);
    EXPECT_EQ(left->current_water_resolution.load(),
              state >= 4 ? 0 : (state >= 2 ? saved_resolution : session_resolution));
    EXPECT_EQ(right->current_water_resolution.load(), left->current_water_resolution.load());
    EXPECT_EQ(right->has_water_sim.load(), state < 2 || state == 5);
    EXPECT_EQ(left->has_water_authority(), state != 2);
    EXPECT_EQ(right->has_water_authority(), state != 2);
    if (state >= 2) {
        EXPECT_EQ(left->water_depth_mm, saved->water_depth_mm);
        EXPECT_EQ(left->water_bed_mm, saved->water_bed_mm);
        EXPECT_EQ(left->water_edge_flux, saved->water_edge_flux);
    }
    EXPECT_EQ(right->is_water_sleeping.load(), state == 0 || state >= 3);
    if (state >= 3) {
        EXPECT_EQ(right->ticks_below_threshold, 37);
        EXPECT_EQ(right->max_water_delta_last_tick, 0.125f);
        EXPECT_EQ(right->water_mesh_dirty_ticks, 9);
        EXPECT_EQ(right->water_level_data, saved->water_level_data);
        EXPECT_EQ(right->water_flow_data, saved->water_flow_data);
        EXPECT_EQ(right->water_sim_terrain_height, saved->water_sim_terrain_height);
    }
    EXPECT_TRUE(left->same_water_state(*right));
    EXPECT_EQ(left->water_rest_level, right->water_rest_level);
    EXPECT_EQ(left->water_src_mm, right->water_src_mm);
    EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*left),
              Persistence::SerializeChunkAuthoritySnapshotJson(*right));
    WorldStreamingState left_state, right_state;
    ASSERT_TRUE(left_state.insert_chunk(left));
    ASSERT_TRUE(right_state.insert_chunk(right));
    EXPECT_EQ(Persistence::ComputeRegionContentHash(left_state),
              Persistence::ComputeRegionContentHash(right_state));
    EXPECT_EQ(cold.world.resolve_water_column({0, 0, 0}), right);
    EXPECT_EQ(cold.world.water_columns_generated(), 0u);
}

TEST(WaterSeedInputs, StreamingAndColdColumnRestorationHaveIdenticalWaterAndAuthority) {
    for (const int saved_resolution : {4, 8, 16}) {
        for (const int session_resolution : {8, 16}) {
            // Sleeping, awake, never-seeded, owned dormant and both Off stamps.
            for (int state = 0; state < 6; ++state) {
                ExpectColumnRestorationParity(saved_resolution, session_resolution, state);
            }
        }
    }
}

TEST(WaterSeedInputs, UnclaimedColumnCleanupIsBoundedAndChecksIdentityAfterPartialFailure) {
    ColumnFixture fixture;
    std::array<std::shared_ptr<Chunk>, 5> columns;
    for (int index = 0; index < 5; ++index) {
        columns[static_cast<std::size_t>(index)] =
            fixture.world.resolve_water_column({index, 0, 0});
        ASSERT_NE(columns[static_cast<std::size_t>(index)], nullptr);
    }
    const auto stale = std::make_shared<Chunk>(IVec3(0));
    const std::array stale_candidates{stale, std::shared_ptr<Chunk>{}};
    fixture.world.discard_unclaimed_water_columns(stale_candidates);
    EXPECT_EQ(fixture.world.find_authoritative_chunk({0, 0, 0}), columns[0]);
    // Preserve each kind of claim, even if the authority bit has not been synchronized yet.
    fixture.water.InitializeGeneratedWater(*columns[1]);
    columns[1]->set_water_authority();
    columns[2]->has_water_sim.store(true);
    columns[3]->mark_water_state_dirty();
    columns[3]->clear_water_state_dirty();
    ASSERT_TRUE(fixture.world.unpark_chunk(columns[4]->get_id()));
    const std::vector<std::shared_ptr<Chunk>> oversized(
        Systems::RegionalWater::kMaxSimulationColumns + 1);
    const auto before = fixture.world.parking_status().parked_bytes;
    EXPECT_THROW(fixture.world.discard_unclaimed_water_columns(oversized), std::invalid_argument);
    EXPECT_EQ(fixture.world.parking_status().parked_bytes, before);
    fixture.world.discard_unclaimed_water_columns({});
    fixture.world.discard_unclaimed_water_columns(columns);
    EXPECT_EQ(fixture.world.find_authoritative_chunk({0, 0, 0}), nullptr);
    for (int index = 1; index < 5; ++index) {
        EXPECT_EQ(fixture.world.find_authoritative_chunk({index, 0, 0}),
                  columns[static_cast<std::size_t>(index)]);
    }
    const auto retained_bytes = fixture.world.parking_status().parked_bytes;
    fixture.world.discard_unclaimed_water_columns(columns);
    EXPECT_EQ(fixture.world.parking_status().parked_bytes, retained_bytes);
    // The caller rolls back its earlier candidates when a later column refuses.
    const auto earlier = fixture.world.resolve_water_column({0, 0, 0});
    ASSERT_NE(earlier, nullptr);
    columns[1]->water_edge_flux.clear();
    const auto incomplete = Persistence::SerializeChunkAuthoritySnapshotJson(*columns[1]);
    EXPECT_THROW(fixture.world.resolve_water_column({1, 0, 0}), std::invalid_argument);
    const std::array partial{earlier, columns[1]};
    fixture.world.discard_unclaimed_water_columns(partial);
    EXPECT_EQ(fixture.world.find_authoritative_chunk({0, 0, 0}), nullptr);
    EXPECT_EQ(fixture.world.parking_status().parked_bytes, retained_bytes);
    EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*columns[1]), incomplete);
}

TEST(WaterSeedInputs, ExplicitRegionalOffRetainsLegacyHashAndSaveBytes) {
    SeedFixture implicit(2), explicit_off(2);
    explicit_off.water().SetRegionalScheduling(false);
    for (int tick = 0; tick < 4; ++tick) {
        implicit.tick();
        explicit_off.tick();
        ExpectSameWater(implicit, explicit_off);
        WorldStreamingState a, b;
        for (const auto& [id, chunk] : implicit.chunks()) {
            a.insert_chunk(chunk);
            b.insert_chunk(explicit_off.chunks().at(id));
            EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*chunk),
                      Persistence::SerializeChunkRecordPayloadJson(*explicit_off.chunks().at(id)));
        }
        EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(a),
                  Persistence::ComputeWorldStreamingStateHash(b));
    }
}
} // namespace

namespace {
namespace {
// Ticks until the crest column carries a live grid with generated depth. Columns that
// straddle a region seam fund their interior windows after the seam faces, so the
// number of ticks varies with the anchor offset; the cap only bounds a failing run.
void TickUntilCrestHasLiveWater(world::GameSession& session,
                                const Vec3& anchor,
                                const Vec3& crest) {
    constexpr int kMaxTicks = 400;
    auto* ws = session.GetWorldSystem();
    ASSERT_NE(ws, nullptr);
    for (int tick = 0; tick < kMaxTicks; ++tick) {
        ws->update(session.GetRegistry(), anchor, session.GetPhysicsSystem());
        ws->wait_for_streaming_jobs();
        ASSERT_EQ(session.TickSimulation(1.0 / 30.0), 1u);
        ws->wait_for_streaming_jobs();
        ASSERT_FALSE(session.GetRegionSchedulerFault());
        if (tick >= 29 && ws->debug_water_grid_at(crest.x, crest.z) &&
            ws->live_water_surface_at(crest.x, crest.z) - ws->GetTerrainHeightAt(crest.x, crest.z) >
                0.05f) {
            return;
        }
    }
}
} // namespace

TEST(WaterSeedInputs, WaterCrestChunkTwoChunksFromAnchorGetsLiveGrid) {
    const TestSupport::HeadlessRoot root;
    // The surveyed crest at these coordinates belongs to the revision 2 river field.
    const auto preset = TestSupport::ReadClockTestFile(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "test/fixtures/worldgen/default-rev8.json");
    const Vec3 crest(60.0f, 18.08f, -452.0f);
    // Repeat (2,0) in a fresh session to compare exact surfaces and grid membership.
    const std::array<std::array<int, 2>, 8> offsets{
        {{2, 0}, {0, 2}, {2, 2}, {-2, 0}, {0, 0}, {1, 0}, {3, 0}, {2, 0}}};
    std::uint32_t reference_surface = 0;
    std::vector<IVec3> reference_grids;
    for (std::size_t run = 0; run < offsets.size(); ++run) {
        const auto& offset = offsets[run];
        SCOPED_TRACE(::testing::Message() << run << ':' << offset[0] << ',' << offset[1]);
        JobSystem jobs;
        jobs.startup(2);
        world::GameSession session;
        session.SetJobSystem(&jobs);
        session.SetRootPath(root.root_string());
        ASSERT_TRUE(session.CreateWorld(
            "Water crest " + std::to_string(run), "424242", "default", &preset));
        auto* ws = session.GetWorldSystem();
        ASSERT_NE(ws, nullptr);
        ws->debug_set_streaming_radius_cap(8);
        const auto anchor = crest + Vec3(static_cast<float>(offset[0] * CHUNK_SIZE_X),
                                         0.0f,
                                         static_cast<float>(offset[1] * CHUNK_SIZE_Z));
        ws->update(session.GetRegistry(), anchor, session.GetPhysicsSystem());
        ASSERT_TRUE(ws->EnsureSurfaceReadyNear(anchor, session.GetPhysicsSystem(), 12, 4));
        ws->wait_for_streaming_jobs();
        session.SetLocalPlayerSimulationPosition(anchor, true);
        const std::array anchors{anchor};
        ASSERT_TRUE(session.SetHostSimulationAnchors(anchors));
        ASSERT_NO_FATAL_FAILURE(TickUntilCrestHasLiveWater(session, anchor, crest));
        // Detected crests also admit the three-chunk offset beyond the ring.
        EXPECT_TRUE(ws->debug_water_grid_at(crest.x, crest.z));
        {
            // The funded columns seed over several ticks, so the live depth is
            // checked once the tick loop has seen the crest wet.
            const float depth = ws->live_water_surface_at(crest.x, crest.z) -
                                ws->GetTerrainHeightAt(crest.x, crest.z);
            EXPECT_GT(depth, 0.05f);
        }
        if (offset[0] == 2 && offset[1] == 0) {
            const auto surface =
                std::bit_cast<std::uint32_t>(ws->live_water_surface_at(crest.x, crest.z));
            const auto grids = ws->debug_water_grid_chunk_coords(10000);
            if (run == 0) {
                reference_surface = surface;
                reference_grids = grids;
            } else {
                EXPECT_EQ(surface, reference_surface);
                EXPECT_EQ(grids, reference_grids);
            }
        }
    }
}

TEST(WaterSeedInputs, WaterCrestChunkDistantFromEveryAnchorGetsLiveGrid) {
    const TestSupport::HeadlessRoot root;
    // The surveyed crest at these coordinates belongs to the revision 2 river field.
    const auto preset = TestSupport::ReadClockTestFile(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "test/fixtures/worldgen/default-rev8.json");
    const Vec3 crest(60.0f, 18.08f, -452.0f);
    // Every anchor remains in crest owner (0,-1), including the negative X offset.
    // Repeat four chunks in fresh sessions to pin columns and live surface bits.
    const std::array<std::array<int, 2>, 7> offsets{
        {{3, 0}, {0, 3}, {3, 3}, {-3, 0}, {6, 0}, {4, 0}, {4, 0}}};
    std::vector<ChunkID> reference_crests;
    std::vector<IVec3> reference_grids;
    std::uint32_t reference_surface = 0;
    for (std::size_t run = 0; run < offsets.size(); ++run) {
        SCOPED_TRACE(run);
        JobSystem jobs;
        jobs.startup(2);
        world::GameSession session;
        session.SetJobSystem(&jobs);
        session.SetRootPath(root.root_string());
        ASSERT_TRUE(session.CreateWorld(
            "Distant water crest " + std::to_string(run), "424242", "default", &preset));
        auto* ws = session.GetWorldSystem();
        ASSERT_NE(ws, nullptr);
        ws->debug_set_streaming_radius_cap(8);
        const auto& offset = offsets[run];
        const auto anchor = crest + Vec3(static_cast<float>(offset[0] * CHUNK_SIZE_X),
                                         0.0f,
                                         static_cast<float>(offset[1] * CHUNK_SIZE_Z));
        EXPECT_EQ(world::ActiveRegionLedger::region_at(anchor),
                  world::ActiveRegionLedger::region_at(crest));
        ws->update(session.GetRegistry(), anchor, session.GetPhysicsSystem());
        ASSERT_TRUE(ws->EnsureSurfaceReadyNear(anchor, session.GetPhysicsSystem(), 12, 4));
        ws->wait_for_streaming_jobs();
        session.SetLocalPlayerSimulationPosition(anchor, true);
        const std::array anchors{anchor};
        ASSERT_TRUE(session.SetHostSimulationAnchors(anchors));
        ASSERT_NO_FATAL_FAILURE(TickUntilCrestHasLiveWater(session, anchor, crest));
        EXPECT_TRUE(ws->debug_water_grid_at(crest.x, crest.z));
        // The funded columns seed over several ticks, so the live depth is checked
        // once the tick loop has seen the crest wet.
        EXPECT_GT(ws->live_water_surface_at(crest.x, crest.z) -
                      ws->GetTerrainHeightAt(crest.x, crest.z),
                  0.05f);
        if (offset[0] == 4) {
            const auto surface =
                std::bit_cast<std::uint32_t>(ws->live_water_surface_at(crest.x, crest.z));
            const auto grids = ws->debug_water_grid_chunk_coords(10000);
            if (run == 5) {
                reference_crests = ws->waterfall_crest_columns();
                reference_grids = grids;
                reference_surface = surface;
            } else {
                EXPECT_EQ(ws->waterfall_crest_columns(), reference_crests);
                EXPECT_EQ(grids, reference_grids);
                EXPECT_EQ(surface, reference_surface);
            }
        }
    }
}

TEST(WaterSeedInputs, GeneratedCrestColumnsMatchUnfilteredSitesAndCacheAcrossReaders) {
    for (const int seed : {424242, 777}) {
        SCOPED_TRACE(seed);
        SHIELD_WorldSystem world(nullptr, nullptr, Systems::TerrainGenParams{}, seed);
        EXPECT_EQ(world.waterfall_crest_scan_count(), 0u);
        const auto sites = World::DetectWaterfalls(world);
        std::vector<ChunkID> expected;
        for (const auto& site : sites) {
            const auto coords =
                SHIELD_WorldSystem::world_to_chunk_coords({site.crest.x, 0.0f, site.crest.z});
            if (coords.x >= Chunk::kPackedMinXz && coords.x <= Chunk::kPackedMaxXz &&
                coords.z >= Chunk::kPackedMinXz && coords.z <= Chunk::kPackedMaxXz) {
                expected.push_back(Chunk::calculate_id(coords));
            }
        }
        std::sort(expected.begin(), expected.end());
        expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
        std::array<std::vector<ChunkID>, 2> results;
        std::thread first([&] { results[0] = world.waterfall_crest_columns(); });
        std::thread second([&] { results[1] = world.waterfall_crest_columns(); });
        first.join();
        second.join();
        EXPECT_EQ(results[0], expected);
        EXPECT_EQ(results[1], expected);
        const auto& cached = world.waterfall_crest_columns();
        EXPECT_EQ(&cached, &world.waterfall_crest_columns());
        EXPECT_EQ(cached, expected);
        EXPECT_EQ(world.waterfall_crest_scan_count(), 1u);
        WaterSystem water(nullptr, &world);
        world.SetWaterSystem(&water);
        const auto chunk = std::make_shared<Chunk>(IVec3(0));
        water.InitializeGeneratedWater(*chunk);
        const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{{chunk->get_id(), chunk}};
        const auto epoch = world.water_epoch();
        EXPECT_GT(water.EditTerrainBed(Vec3(8, 0, 8), 100, 16.0f, &chunks), 0);
        EXPECT_GT(world.water_epoch(), epoch);
        EXPECT_EQ(world.waterfall_crest_columns(), expected);
        EXPECT_EQ(world.waterfall_crest_scan_count(), 1u);
        world.SetWaterSystem(nullptr);
        world.clear_world(nullptr);
        EXPECT_EQ(world.waterfall_crest_columns(), expected);
        EXPECT_EQ(world.waterfall_crest_scan_count(), 1u);
        auto params = world.get_params();
        params.rivers_enabled = false;
        params.lakes_enabled = false; // An empty survey requires both sources to be disabled.
        world.set_params(params);
        EXPECT_EQ(world.waterfall_crest_scan_count(), 0u);
        EXPECT_TRUE(world.waterfall_crest_columns().empty());
        EXPECT_EQ(world.waterfall_crest_scan_count(), 1u);
        world.set_seed(seed + 1);
        EXPECT_EQ(world.waterfall_crest_scan_count(), 0u);
        EXPECT_TRUE(world.waterfall_crest_columns().empty());
        EXPECT_EQ(world.waterfall_crest_scan_count(), 1u);
    }
}

TEST(WaterSeedInputs, SessionRegionalParticipantsIgnoreCameraStreamingAndWorkerReadiness) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession left(profile, world::GameSession::AuthorityProfileTestOnly{});
    world::GameSession right(profile, world::GameSession::AuthorityProfileTestOnly{});
    for (auto* session : {&left, &right}) {
        session->SetJobSystem(&jobs);
        session->SetRootPath(root.root_string());
        session->SetActiveRegionsEnabled(true);
        session->SetWeatherRainEnabled(false);
        ASSERT_TRUE(session->CreateTransientWorld("Water participants", "777", "default"));
        // The funded ring and source columns are the subject here, not crest funding.
        session->GetWorldSystem()->debug_set_waterfall_crest_columns({});
        session->SetReplicatedSimulationAnchors({Vec3(40, 0, 40)});
        const auto source = session->GetRegistry().create();
        session->GetRegistry().emplace<Components::TransformComponent>(source).position =
            Vec3(40, -100, 40);
        session->GetRegistry().emplace<Components::FlowingWaterSourceComponent>(source).flow_rate =
            1.0f;
    }
    // Model opposite owner-thread publication orders without timing or worker sleeps.
    // The ready peer has coarser renderer data; the other still has Loading placeholders.
    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> left_streamed, right_streamed;
    for (int index = 0; index < 3; ++index) {
        auto pending = std::make_shared<Chunk>(IVec3(index, 0, 1));
        ASSERT_TRUE(left.GetWorldSystem()->adopt_streamed_chunk(pending));
        pending->set_state(ChunkState::Loading);
        auto poison = std::make_shared<HighWaterSeedInputs>();
        poison->terrain.fill(10000.0f);
        pending->stage_water_seed_inputs(poison);
        left_streamed.emplace(pending->get_id(), pending);
        auto ready = std::make_shared<Chunk>(IVec3(2 - index, 0, 2));
        right.GetWorldSystem()->GenerateChunkData(*ready, 4);
        ready->set_state(ChunkState::Idle);
        ASSERT_TRUE(right.GetWorldSystem()->adopt_streamed_chunk(ready));
        auto payload = std::make_shared<HighWaterSeedInputs>();
        {
            const auto scope = right.GetWorldSystem()->acquire_worldgen_sample_scope();
            ComputeHighWaterSeedInputs(*payload, ready->get_coords(), *right.GetWorldSystem());
        }
        ready->stage_water_seed_inputs(payload);
        right_streamed.emplace(ready->get_id(), ready);
    }
    // Different renderer subsets also include an unrelated, pristine column.
    const auto unrelated = std::make_shared<Chunk>(IVec3(100, 0, 100));
    ASSERT_TRUE(right.GetWorldSystem()->adopt_streamed_chunk(unrelated));
    right_streamed.emplace(unrelated->get_id(), unrelated);
    for (auto* session : {&left, &right}) {
        const auto camera = session->GetRegistry().create();
        session->GetRegistry().emplace<Components::TransformComponent>(camera).position =
            session == &left ? Vec3(24, 200, 24) : Vec3(-65536, 500, 65536);
        session->GetWaterSystem()->set_camera_entity(camera);
    }
    for (int tick = 0; tick < 4; ++tick) {
        SCOPED_TRACE(tick);
        left.GetWaterSystem()->update(left.GetRegistry(), left_streamed);
        right.GetWaterSystem()->update(right.GetRegistry(), right_streamed);
        ASSERT_EQ(left.TickSimulation(SECONDS_PER_TICK), 1u);
        ASSERT_EQ(right.TickSimulation(SECONDS_PER_TICK), 1u);
        ASSERT_FALSE(left.GetRegionSchedulerFault().has_value());
        ASSERT_FALSE(right.GetRegionSchedulerFault().has_value());
        EXPECT_EQ(left.GetActiveRegionLedger().encode(), right.GetActiveRegionLedger().encode());
        EXPECT_EQ(left.ComputeChunkStateHash(), right.ComputeChunkStateHash());
        EXPECT_EQ(left.GetWaterSystem()->regional_work(), right.GetWaterSystem()->regional_work());
        const std::array anchors{Vec3(24, 0, 24)};
        const std::array sources{Vec3(24, -100, 24)};
        const auto columns =
            Systems::RegionalWater::SelectColumns(anchors,
                                                  sources,
                                                  left.GetActiveRegionLedger(),
                                                  left.GetWorldSystem()->waterfall_crest_columns());
        EXPECT_EQ(left.GetWaterSystem()->regional_work().residents_visited, columns.size);
        EXPECT_LE(left.GetWaterSystem()->regional_work().total_cells, 4096u);
        WorldStreamingState a, b;
        for (int z = 0; z <= 4; ++z) {
            for (int x = 0; x <= 4; ++x) {
                const auto first = left.GetWorldSystem()->find_authoritative_chunk({x, 0, z});
                const auto second = right.GetWorldSystem()->find_authoritative_chunk({x, 0, z});
                EXPECT_EQ(first && first->has_water_authority(),
                          second && second->has_water_authority());
                if (!first || !second) {
                    for (const auto& unclaimed : {first, second}) {
                        if (unclaimed) {
                            EXPECT_FALSE(unclaimed->has_water_authority());
                            EXPECT_FALSE(unclaimed->has_water_sim.load());
                        }
                    }
                    continue;
                }
                ASSERT_NE(first, nullptr);
                ASSERT_NE(second, nullptr);
                EXPECT_EQ(first->water_depth_mm, second->water_depth_mm);
                EXPECT_EQ(first->water_bed_mm, second->water_bed_mm);
                EXPECT_EQ(first->water_edge_flux, second->water_edge_flux);
                ASSERT_EQ(first->water_level_data.size(), second->water_level_data.size());
                for (std::size_t cell = 0; cell < first->water_level_data.size(); ++cell) {
                    EXPECT_EQ(std::bit_cast<std::uint32_t>(first->water_level_data[cell]),
                              std::bit_cast<std::uint32_t>(second->water_level_data[cell]));
                }
                a.insert_chunk(first);
                b.insert_chunk(second);
            }
        }
        EXPECT_EQ(Persistence::ComputeWorldStreamingStateSubHashes(a).water,
                  Persistence::ComputeWorldStreamingStateSubHashes(b).water);
    }
    EXPECT_GT(left.GetWaterSystem()->debug_source_injected_mm(), 0);
}

} // namespace

namespace {
TEST(WaterSeedInputs, ExplicitLegacyAuthorityProfileKeepsLegacyWaterWithActiveRegionsOn) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = false};
    world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    session.SetParkedBytesLimit(1);
    ASSERT_TRUE(session.CreateTransientWorld("Legacy regional water", "777", "default"));
    session.SetReplicatedSimulationAnchors({Vec3(24, 0, 24)});
    const auto chunk = std::make_shared<Chunk>(IVec3(0));
    ASSERT_TRUE(session.GetWorldSystem()->adopt_streamed_chunk(chunk));
    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{{chunk->get_id(), chunk}};
    session.GetWaterSystem()->SetHydrology(true, 1, 0);
    session.GetWaterSystem()->update(session.GetRegistry(), chunks);
    ASSERT_TRUE(chunk->has_complete_water_state());
    session.GetWorldSystem()->sync_water_authority();
    const auto before = Persistence::SerializeChunkRecordPayloadJson(*chunk);
    ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
    EXPECT_FALSE(session.GetRegionSchedulerFault().has_value());
    EXPECT_EQ(session.GetWaterSystem()->regional_work().total_cells, 0u);
    EXPECT_EQ(session.GetWorldSystem()->water_columns_generated(), 0u);
    EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*chunk), before);
}

TEST(WaterSeedInputs, RegionalPressureDefersIdenticallyWithOppositeRendererResidency) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession absent(profile, world::GameSession::AuthorityProfileTestOnly{});
    world::GameSession resident(profile, world::GameSession::AuthorityProfileTestOnly{});
    for (auto* session : {&absent, &resident}) {
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        session->SetActiveRegionsEnabled(true);
        session->SetParkedBytesLimit(1);
        ASSERT_TRUE(session->CreateTransientWorld("Water pressure", "777", "default"));
        session->SetReplicatedSimulationAnchors({Vec3(24, 0, 24)});
    }
    for (int z = 0; z < 3; ++z) {
        for (int x = 0; x < 3; ++x) {
            const auto chunk = std::make_shared<Chunk>(IVec3(x, 0, z));
            ASSERT_TRUE(resident.GetWorldSystem()->adopt_streamed_chunk(chunk));
        }
    }
    for (int tick = 0; tick < 3; ++tick) {
        for (auto* session : {&absent, &resident}) {
            ASSERT_EQ(session->TickSimulation(SECONDS_PER_TICK), 1u);
            EXPECT_FALSE(session->GetRegionSchedulerFault().has_value());
            EXPECT_TRUE(session->GetWaterSystem()->regional_work().visits.empty());
            EXPECT_EQ(session->GetWorldSystem()->water_columns_generated(), 0u);
            EXPECT_TRUE(session->GetWorldSystem()->persistence_save_requested());
        }
        EXPECT_EQ(absent.GetWaterSystem()->regional_work(),
                  resident.GetWaterSystem()->regional_work());
        EXPECT_EQ(TestSupport::SessionWorldHash(absent), TestSupport::SessionWorldHash(resident));
        EXPECT_EQ(absent.GetActiveRegionLedger().encode(),
                  resident.GetActiveRegionLedger().encode());
    }
}

TEST(WaterSeedInputs, RegionalWaterRewindMatchesUninterruptedSavedTimeline) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession rewind(profile, world::GameSession::AuthorityProfileTestOnly{});
    world::GameSession control(profile, world::GameSession::AuthorityProfileTestOnly{});
    for (auto* session : {&rewind, &control}) {
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        session->SetActiveRegionsEnabled(true);
    }
    ASSERT_TRUE(rewind.CreateWorld("Water rewind", "777", "default"));
    ASSERT_TRUE(control.CreateTransientWorld("Water control", "777", "default"));
    rewind.SetReplicatedSimulationAnchors({Vec3(24, 0, 24)});
    ASSERT_EQ(rewind.TickSimulation(SECONDS_PER_TICK), 1u);
    const auto saved_tick = rewind.GetSimulationTickCount();
    const auto snapshot = root.path() / "water-snapshot";
    ASSERT_TRUE(rewind.SaveWorldStateTo(snapshot));
    ASSERT_TRUE(control.LoadWorldStateFrom(snapshot));
    for (int tick = 0; tick < 3; ++tick) {
        ASSERT_EQ(rewind.TickSimulation(SECONDS_PER_TICK), 1u);
    }
    ASSERT_GT(rewind.GetSimulationTickCount(), saved_tick);
    ASSERT_TRUE(rewind.LoadWorldStateFrom(snapshot));
    EXPECT_EQ(rewind.GetSimulationTickCount(), saved_tick);
    EXPECT_EQ(TestSupport::SessionWorldHash(rewind), TestSupport::SessionWorldHash(control));
    EXPECT_EQ(rewind.GetActiveRegionLedger().encode(), control.GetActiveRegionLedger().encode());
    for (int tick = 0; tick < 3; ++tick) {
        for (auto* session : {&rewind, &control}) {
            ASSERT_EQ(session->TickSimulation(SECONDS_PER_TICK), 1u);
            ASSERT_FALSE(session->GetRegionSchedulerFault().has_value());
        }
        EXPECT_EQ(TestSupport::SessionWorldHash(rewind), TestSupport::SessionWorldHash(control));
        EXPECT_EQ(rewind.ComputeChunkStateHash(), control.ComputeChunkStateHash());
        EXPECT_EQ(rewind.GetActiveRegionLedger().encode(),
                  control.GetActiveRegionLedger().encode());
        EXPECT_EQ(rewind.GetWaterSystem()->regional_work(),
                  control.GetWaterSystem()->regional_work());
    }
}

TEST(WaterSeedInputs, RegionalSimulationAnchorsPreferReplicatedIncludingEmpty) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
    session.SetJobSystem(&jobs);
    session.SetRootPath(root.root_string());
    session.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(session.CreateTransientWorld("Water anchors", "777", "default"));
    // With no replicated set, use the ledger's local simulation anchor.
    ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault().has_value());
    const auto& fallback_anchor = session.GetActiveRegionLedger().local_anchor();
    ASSERT_TRUE(fallback_anchor.has_value());
    const auto& crests = session.GetWorldSystem()->waterfall_crest_columns();
    if (fallback_anchor) {
        const std::array fallback{*fallback_anchor};
        const auto initial = Systems::RegionalWater::SelectColumns(
            fallback, {}, session.GetActiveRegionLedger(), crests);
        EXPECT_EQ(session.GetWaterSystem()->regional_work().residents_visited, initial.size);
    }
    session.SetReplicatedSimulationAnchors({});
    ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault().has_value());
    const auto crest_only =
        Systems::RegionalWater::SelectColumns({}, {}, session.GetActiveRegionLedger(), crests);
    EXPECT_EQ(session.GetWaterSystem()->regional_work().residents_visited, crest_only.size);
    session.SetReplicatedSimulationAnchors({Vec3(1064, 0, 1064)});
    ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault().has_value());
    const std::array published{Vec3(1064, 0, 1064)};
    const auto selected = Systems::RegionalWater::SelectColumns(
        published, {}, session.GetActiveRegionLedger(), crests);
    EXPECT_EQ(session.GetWaterSystem()->regional_work().residents_visited, selected.size);
    ASSERT_FALSE(session.GetWaterSystem()->regional_work().visits.empty());
    for (const auto id : session.GetWaterSystem()->regional_work().visits) {
        EXPECT_TRUE(
            std::binary_search(selected.ids.begin(),
                               selected.ids.begin() + static_cast<std::ptrdiff_t>(selected.size),
                               id));
    }
}

TEST(WaterSeedInputs, RegionalWaterInvalidSourcesLatchFaultBeforeAdmission) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    for (const bool overflow : {false, true}) {
        SCOPED_TRACE(overflow);
        world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
        session.SetJobSystem(&jobs);
        session.SetRootPath(root.root_string());
        session.SetActiveRegionsEnabled(true);
        ASSERT_TRUE(session.CreateTransientWorld("Invalid water", "777", "default"));
        session.SetReplicatedSimulationAnchors({});
        const std::size_t count = overflow ? Systems::RegionalWater::kMaxSimulationSources + 1 : 1;
        for (std::size_t index = 0; index < count; ++index) {
            const auto source = session.GetRegistry().create();
            session.GetRegistry().emplace<Components::TransformComponent>(source).position =
                Vec3(24, 0, 24);
            session.GetRegistry()
                .emplace<Components::FlowingWaterSourceComponent>(source)
                .flow_rate = overflow ? 1.0f : -1.0f;
        }
        ASSERT_EQ(session.TickSimulation(SECONDS_PER_TICK), 1u);
        ASSERT_TRUE(session.GetRegionSchedulerFault().has_value());
        EXPECT_EQ(session.GetWorldSystem()->water_columns_generated(), 0u);
        EXPECT_TRUE(session.GetWorldSystem()->snapshot_authoritative_chunks().empty());
        EXPECT_TRUE(session.GetWaterSystem()->regional_work().visits.empty());
        const auto ledger = session.GetActiveRegionLedger().encode();
        EXPECT_EQ(session.TickSimulation(SECONDS_PER_TICK), 0u);
        EXPECT_EQ(session.GetActiveRegionLedger().encode(), ledger);
    }
}

void PrepareRegionalWaterSnapshot(world::GameSession& session,
                                  const TestSupport::HeadlessRoot& root,
                                  const std::filesystem::path& snapshot,
                                  const std::string& saved,
                                  const std::vector<IVec3>& inventory,
                                  const std::string& name) {
    session.SetRootPath(root.root_string());
    session.SetActiveRegionsEnabled(true);
    session.SetWeatherRainEnabled(false);
    // Regional saves refuse transient worlds, so each peer owns a named world.
    ASSERT_TRUE(session.CreateWorld(name, "777", "default"));
    ASSERT_EQ(session.GetWaterSystem()->sim_resolution(), 16);
    session.NotifyGroundObjectEdit(Vec3(24, 0, 24));
    WorldStreamingState state;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(saved, state, errors));
    ASSERT_TRUE(errors.empty());
    for (const auto& chunk : state.snapshot_chunks()) {
        ASSERT_TRUE(session.GetWorldSystem()->adopt_streamed_chunk(chunk));
    }
    ASSERT_TRUE(session.SaveWorldStateTo(snapshot, nullptr, true));
    ASSERT_TRUE(session.LoadWorldStateFrom(snapshot));
    EXPECT_EQ(session.GetWorldSystem()->durable_chunk_inventory().size(), inventory.size());
    // Keep the session's real committed reader and index, varying only residency.
    session.GetWorldSystem()->clear_world(session.GetPhysicsSystem());
    session.GetWorldSystem()->replace_durable_chunks(inventory);
    session.SetReplicatedSimulationAnchors({Vec3(40, 0, 40)});
}

TEST(WaterSeedInputs, RegionalSavedResolutionParityAcrossBootStreamingAndColdResolution) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    for (const bool sleeping : {false, true}) {
        SCOPED_TRACE(sleeping);
        world::GameSession streamed(profile, world::GameSession::AuthorityProfileTestOnly{});
        world::GameSession cold(profile, world::GameSession::AuthorityProfileTestOnly{});
        std::vector<IVec3> inventory;
        WorldStreamingState original;
        for (int z = 0; z <= 4; ++z) {
            for (int x = 0; x <= 4; ++x) {
                const auto chunk = std::make_shared<Chunk>(IVec3(x, 0, z));
                chunk->heightmap_data.assign(289, 1.0f);
                chunk->has_water_sim.store(true);
                chunk->current_water_resolution.store(8);
                chunk->water_bed_mm.assign(64, 1000);
                chunk->water_depth_mm.assign(64, 2000);
                chunk->water_edge_flux.assign(128, 0);
                chunk->water_level_data.assign(64, 3.0f);
                chunk->water_sim_terrain_height.assign(64, 1.0f);
                chunk->water_flow_data.assign(64, Vec2(0));
                chunk->is_water_sleeping.store(sleeping);
                chunk->ticks_below_threshold = sleeping ? 120 : 0;
                chunk->set_water_authority();
                ASSERT_TRUE(chunk->has_complete_water_state());
                ASSERT_TRUE(original.insert_chunk(chunk));
                inventory.push_back(chunk->get_coords());
            }
        }
        const auto saved = Persistence::SerializeWorldStreamingStateSnapshotJson(original, true);
        for (auto* session : {&streamed, &cold}) {
            session->SetJobSystem(&jobs);
            const auto snapshot = root.path() / (sleeping ? "sleeping-water" : "awake-water") /
                                  (session == &streamed ? "streamed" : "cold");
            const std::string name = std::string(sleeping ? "Sleeping" : "Awake") + " water " +
                                     (session == &streamed ? "streamed" : "cold");
            ASSERT_NO_FATAL_FAILURE(
                PrepareRegionalWaterSnapshot(*session, root, snapshot, saved, inventory, name));
        }
        // Exercise both eager callers. The cold peer resolves only after funding.
        for (const auto& coords : inventory) {
            ASSERT_TRUE(streamed.GetWorldSystem()->restore_authoritative_chunk(coords));
            ASSERT_FALSE(streamed.GetWorldSystem()->durable_read_failed());
        }
        EXPECT_EQ(streamed.GetWorldSystem()->MigrateWaterSimResolution(), 0u);
        for (const auto& coords : inventory) {
            const auto chunk = streamed.GetWorldSystem()->find_streamed_chunk(coords);
            ASSERT_NE(chunk, nullptr);
            EXPECT_EQ(chunk->current_water_resolution.load(), 8);
            EXPECT_EQ(chunk->is_water_sleeping.load(), sleeping);
        }
        for (int tick = 0; tick < 3; ++tick) {
            for (auto* session : {&streamed, &cold}) {
                ASSERT_EQ(session->TickSimulation(SECONDS_PER_TICK), 1u);
                ASSERT_FALSE(session->GetRegionSchedulerFault().has_value());
                ASSERT_FALSE(session->ComputeChunkStateHash().empty());
                EXPECT_LE(session->GetWaterSystem()->regional_work().total_cells, 4096u);
            }
            if (tick == 0) {
                EXPECT_GT(streamed.GetWaterSystem()->regional_work().preparation_cells, 0u);
            }
            EXPECT_EQ(streamed.GetWaterSystem()->regional_work(),
                      cold.GetWaterSystem()->regional_work());
            EXPECT_EQ(streamed.GetActiveRegionLedger().encode(),
                      cold.GetActiveRegionLedger().encode());
            EXPECT_EQ(streamed.ComputeChunkStateHash(), cold.ComputeChunkStateHash());
            EXPECT_EQ(TestSupport::SessionWorldHash(streamed), TestSupport::SessionWorldHash(cold));
            for (const auto& coords : inventory) {
                const auto first = streamed.GetWorldSystem()->find_authoritative_chunk(coords);
                const auto second = cold.GetWorldSystem()->find_authoritative_chunk(coords);
                ASSERT_NE(first, nullptr);
                ASSERT_NE(second, nullptr);
                EXPECT_TRUE(first->same_water_state(*second));
                EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*first),
                          Persistence::SerializeChunkRecordPayloadJson(*second));
            }
        }
    }
}

TEST(WaterSeedInputs, RegionalWaterProfileIsDormantWithActiveRegionsOff) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    const world::GameSession::AuthorityProfileOptions legacy_profile{.regional_water = false};
    world::GameSession legacy(legacy_profile, world::GameSession::AuthorityProfileTestOnly{});
    world::GameSession candidate(profile, world::GameSession::AuthorityProfileTestOnly{});
    for (auto* session : {&legacy, &candidate}) {
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        session->SetActiveRegionsEnabled(false);
        ASSERT_TRUE(session->CreateWorld("Legacy water", "777", "default"));
        session->GetWaterSystem()->SetHydrology(true, 1, 0);
    }
    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> legacy_chunks, candidate_chunks;
    for (auto* chunks : {&legacy_chunks, &candidate_chunks}) {
        const auto chunk = std::make_shared<Chunk>(IVec3(0));
        chunks->emplace(chunk->get_id(), chunk);
    }
    ASSERT_TRUE(legacy.GetWorldSystem()->adopt_streamed_chunk(legacy_chunks.begin()->second));
    ASSERT_TRUE(candidate.GetWorldSystem()->adopt_streamed_chunk(candidate_chunks.begin()->second));
    for (int tick = 0; tick < 2; ++tick) {
        legacy.GetWaterSystem()->update(legacy.GetRegistry(), legacy_chunks);
        candidate.GetWaterSystem()->update(candidate.GetRegistry(), candidate_chunks);
        for (auto* session : {&legacy, &candidate}) {
            ASSERT_EQ(session->TickSimulation(SECONDS_PER_TICK), 1u);
            ASSERT_FALSE(session->GetRegionSchedulerFault().has_value());
            EXPECT_EQ(session->GetWaterSystem()->regional_work().total_cells, 0u);
        }
        EXPECT_TRUE(legacy_chunks.begin()->second->has_complete_water_state());
        EXPECT_TRUE(candidate_chunks.begin()->second->has_complete_water_state());
        EXPECT_EQ(TestSupport::SessionWorldHash(legacy), TestSupport::SessionWorldHash(candidate));
        EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*legacy_chunks.begin()->second),
                  Persistence::SerializeChunkRecordPayloadJson(*candidate_chunks.begin()->second));
    }
    const auto legacy_save = root.path() / "legacy-water-snapshot";
    const auto candidate_save = root.path() / "candidate-water-snapshot";
    ASSERT_TRUE(legacy.SaveWorldStateTo(legacy_save));
    ASSERT_TRUE(candidate.SaveWorldStateTo(candidate_save));
    const auto saved_bytes = TestSupport::ReadClockTestFile(
        Persistence::WorldSaveService::region_file_path(legacy_save, 0, 0));
    ASSERT_FALSE(saved_bytes.empty());
    EXPECT_EQ(saved_bytes,
              TestSupport::ReadClockTestFile(
                  Persistence::WorldSaveService::region_file_path(candidate_save, 0, 0)));
    legacy.GetWaterSystem()->update(legacy.GetRegistry(), legacy_chunks);
    candidate.GetWaterSystem()->update(candidate.GetRegistry(), candidate_chunks);
    ASSERT_EQ(legacy.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_EQ(candidate.TickSimulation(SECONDS_PER_TICK), 1u);
    ASSERT_TRUE(legacy.LoadWorldStateFrom(legacy_save));
    ASSERT_TRUE(candidate.LoadWorldStateFrom(candidate_save));
    EXPECT_EQ(TestSupport::SessionWorldHash(legacy), TestSupport::SessionWorldHash(candidate));
    const auto legacy_chunk = legacy.GetWorldSystem()->find_authoritative_chunk({0, 0, 0});
    const auto candidate_chunk = candidate.GetWorldSystem()->find_authoritative_chunk({0, 0, 0});
    ASSERT_NE(legacy_chunk, nullptr);
    ASSERT_NE(candidate_chunk, nullptr);
    EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*legacy_chunk),
              Persistence::SerializeChunkRecordPayloadJson(*candidate_chunk));
}

TEST(WaterSeedInputs, FlagOffPreparedAndDirectLoadsPreserveIndependentLegacyWater) {
    const TestSupport::HeadlessRoot root;
    const TestSupport::ScopedTempFile storage("water-world-", ".world");
    JobSystem jobs;
    jobs.startup(1);
    WorldStreamingState original;
    std::vector<std::string> errors;
    for (const bool prepared : {false, true}) {
        SCOPED_TRACE(prepared);
        const world::GameSession::AuthorityProfileOptions profile{.regional_water = false};
        world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
        session.SetJobSystem(&jobs);
        session.SetRootPath(root.root_string());
        session.SetActiveRegionsEnabled(true);
        ASSERT_TRUE(session.CreateTransientWorld("Legacy water", "777", "default"));
        for (const int y : {1, 3}) {
            const auto chunk = original.get_or_create_chunk({0, y, 0});
            session.GetWaterSystem()->InitializeGeneratedWater(*chunk,
                                                               std::vector<float>(64, 100.0f));
            // Indexed layers outside the spawn footprint are restored on demand.
            // A non-surface layer needs terrain as well as owned water.
            chunk->heightmap_data.assign((CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1), 100.0f);
            chunk->set_water_authority();
            chunk->water_depth_mm[0] = y;
            // Legacy per-chunk admission accepts absent render mirrors. They
            // must not trigger the stricter regional migration admission.
            if (y == 1)
                chunk->water_flow_data.clear();
        }
        ASSERT_TRUE(Luminumbra::Test::SaveIndexedWorld(original, storage.Path(), &errors))
            << (errors.empty() ? "" : errors.front());
        // Session entry repairs absent derived mirrors at the saved resolution.
        // Integer water and the independent layer identities must stay unchanged.
        const auto repaired = original.find_chunk({0, 1, 0});
        ASSERT_NE(repaired, nullptr);
        repaired->water_flow_data.assign(repaired->water_depth_mm.size(), Vec2(0.0f));
        if (prepared) {
            const auto options = session.CaptureWorldPreparationOptions();
            EXPECT_FALSE(options.regional_water);
            const auto candidate = world::GameSession::PrepareWorldState(options, storage.Path());
            ASSERT_TRUE(session.AdoptPreparedWorld(candidate)) << session.GetWorldOpenError();
        } else {
            ASSERT_TRUE(session.LoadWorldStateFrom(storage.Path())) << session.GetWorldOpenError();
        }
        for (const int y : {1, 3}) {
            ASSERT_TRUE(session.GetWorldSystem()->restore_authoritative_chunk({0, y, 0}));
            ASSERT_FALSE(session.GetWorldSystem()->durable_read_failed());
            const auto chunk = session.GetWorldSystem()->find_authoritative_chunk({0, y, 0});
            ASSERT_NE(chunk, nullptr);
            EXPECT_TRUE(chunk->same_water_state(*original.find_chunk({0, y, 0})));
            EXPECT_FALSE(chunk->has_pending_water_retirement());
        }
    }
}

TEST(WaterSeedInputs, PreparedWaterProfileMismatchRefusesBeforeLiveWorldChanges) {
    const TestSupport::HeadlessRoot root;
    const TestSupport::ScopedTempFile storage("water-world-", ".world");
    JobSystem jobs;
    jobs.startup(1);
    for (const bool regional_water : {false, true}) {
        SCOPED_TRACE(regional_water);
        const world::GameSession::AuthorityProfileOptions profile{.regional_water = regional_water};
        world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
        session.SetJobSystem(&jobs);
        session.SetRootPath(root.root_string());
        session.SetActiveRegionsEnabled(true);
        ASSERT_TRUE(session.CreateTransientWorld("Water profile", "777", "default"));
        WorldStreamingState original;
        const auto source = original.get_or_create_chunk({0, 1, 0});
        session.GetWaterSystem()->InitializeGeneratedWater(*source, std::vector<float>(64, 100.0f));
        std::vector<std::string> errors;
        ASSERT_TRUE(Luminumbra::Test::SaveIndexedWorld(original, storage.Path(), &errors))
            << (errors.empty() ? "" : errors.front());
        auto options = session.CaptureWorldPreparationOptions();
        options.regional_water = !regional_water;
        const auto candidate = world::GameSession::PrepareWorldState(options, storage.Path());
        ASSERT_NE(candidate, nullptr);
        ASSERT_TRUE(world::GameSession::WorldPreparationError(*candidate).empty());
        const auto live_hash = session.ComputeChunkStateHash();
        EXPECT_FALSE(session.AdoptPreparedWorld(candidate));
        EXPECT_EQ(session.GetWorldOpenError(),
                  "World preparation no longer matches session configuration.");
        EXPECT_EQ(session.ComputeChunkStateHash(), live_hash);
        EXPECT_EQ(session.GetWorldSystem()->find_authoritative_chunk({0, 1, 0}), nullptr);
    }
}

TEST(WaterSeedInputs, RefusedLegacyWaterMigrationPreservesLiveWorldAndLegacyOpening) {
    const TestSupport::HeadlessRoot root;
    const TestSupport::ScopedTempFile storage("water-world-", ".world");
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession regional(profile, world::GameSession::AuthorityProfileTestOnly{});
    world::GameSession legacy;
    for (auto* session : {&regional, &legacy}) {
        session->SetJobSystem(&jobs);
        session->SetRootPath(root.root_string());
    }
    regional.SetActiveRegionsEnabled(true);
    legacy.SetActiveRegionsEnabled(false);
    ASSERT_TRUE(regional.CreateTransientWorld("Water refusal", "777", "default"));
    ASSERT_TRUE(legacy.CreateTransientWorld("Legacy water", "777", "default"));
    const auto live = std::make_shared<Chunk>(IVec3(0, 0, 0));
    regional.GetWaterSystem()->InitializeGeneratedWater(*live, std::vector<float>(64, 100.0f));
    live->mark_water_data_dirty();
    ASSERT_TRUE(regional.GetWorldSystem()->adopt_streamed_chunk(live));
    const auto live_bytes = Persistence::SerializeChunkAuthoritySnapshotJson(*live);
    const auto live_hash = regional.ComputeChunkStateHash();

    WorldStreamingState original;
    for (const int y : {1, 3}) {
        const auto chunk = original.get_or_create_chunk({0, y, 0});
        legacy.GetWaterSystem()->InitializeGeneratedWater(*chunk, std::vector<float>(64, 100.0f));
        chunk->water_depth_mm[0] = y;
        if (y == 3) {
            // Per-chunk admission permits an absent flow mirror. Regional
            // migration must refuse the incomplete layer before adoption.
            chunk->water_flow_data.clear();
            ASSERT_FALSE(Persistence::HasValidWaterColumnState(*chunk));
        }
    }
    std::vector<std::string> errors;
    ASSERT_TRUE(Luminumbra::Test::SaveIndexedWorld(original, storage.Path(), &errors))
        << (errors.empty() ? "" : errors.front());
    EXPECT_FALSE(regional.LoadWorldStateFrom(storage.Path()));
    EXPECT_EQ(regional.GetWorldOpenError(),
              "Saved-input admission refused: incomplete legacy water record.");
    EXPECT_EQ(regional.ComputeChunkStateHash(), live_hash);
    EXPECT_EQ(regional.GetWorldSystem()->find_authoritative_chunk({0, 0, 0}), live);
    EXPECT_EQ(Persistence::SerializeChunkAuthoritySnapshotJson(*live), live_bytes);
    ASSERT_TRUE(legacy.LoadWorldStateFrom(storage.Path()));
    for (const int y : {1, 3}) {
        const auto restored = legacy.GetWorldSystem()->find_authoritative_chunk({0, y, 0});
        ASSERT_NE(restored, nullptr);
        EXPECT_EQ(restored->water_depth_mm[0], y);
    }
    // A truncated flux pair cannot even be published in an indexed world.
    // A failed replacement must leave the previously admitted layers readable.
    const auto malformed = original.find_chunk({0, 3, 0});
    ASSERT_NE(malformed, nullptr);
    ASSERT_FALSE(malformed->water_edge_flux.empty());
    malformed->water_edge_flux.pop_back();
    ASSERT_FALSE(Persistence::HasValidWaterPersistenceState(*malformed));
    EXPECT_FALSE(Luminumbra::Test::SaveIndexedWorld(original, storage.Path(), &errors));
    EXPECT_FALSE(errors.empty());
    EXPECT_TRUE(legacy.LoadWorldStateFrom(storage.Path())) << legacy.GetWorldOpenError();
}

TEST(WaterSeedInputs, WaterOnlyLegacyRetirementsStayDirtyUntilCanonicalCommit) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const world::GameSession::AuthorityProfileOptions profile{.regional_water = true};
    world::GameSession session(profile, world::GameSession::AuthorityProfileTestOnly{});
    session.SetJobSystem(&jobs);
    session.SetRootPath(root.root_string());
    session.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(session.CreateWorld("Water migration", "777", "default"));
    const auto path = session.GetWorldSaveDir();
    WorldStreamingState original;
    const IVec3 layer(0, 2, 0);
    const auto source = original.get_or_create_chunk(layer);
    session.GetWaterSystem()->InitializeGeneratedWater(*source, std::vector<float>(64, 100.0f));
    source->set_state(ChunkState::Loading); // persisted lifecycle has no job in this session
    const Persistence::WorldSaveService service;
    std::vector<std::string> errors;
    {
        Persistence::SaveTransaction transaction(
            path, 0, {}, &Persistence::WorldSaveService::member_digest);
        ASSERT_TRUE(transaction.begin(&errors));
        ASSERT_TRUE(service.save_world(original, path, &errors));
        ASSERT_TRUE(Persistence::WorldSaveService::finalize_indexed_envelope(path, &errors));
        ASSERT_TRUE(transaction.commit(&errors));
    }
    ASSERT_TRUE(session.LoadWorldStateFrom(path)) << session.GetWorldOpenError();
    const auto retired = session.GetWorldSystem()->find_authoritative_chunk(layer);
    ASSERT_NE(retired, nullptr);
    EXPECT_EQ(retired->get_state(), ChunkState::Idle);
    const auto migrated = session.GetWorldSystem()->find_authoritative_chunk({0, 0, 0});
    ASSERT_NE(migrated, nullptr);
    EXPECT_EQ(migrated->get_state(), ChunkState::Idle);
    EXPECT_TRUE(migrated->same_water_state(*source));
    EXPECT_TRUE(retired->is_voxel_data_dirty());
    EXPECT_FALSE(retired->has_terrain_authority());
    EXPECT_FALSE(retired->has_water_authority());
    EXPECT_FALSE(retired->has_water_sim.load());
    EXPECT_TRUE(retired->sdf_data.empty());
    const auto before = session.GetWorldSystem()->durable_chunk_inventory();
    EXPECT_NE(std::find(before.begin(), before.end(), layer), before.end());
    ASSERT_TRUE(session.SaveWorldState());
    EXPECT_FALSE(retired->is_voxel_data_dirty());
    const auto after = session.GetWorldSystem()->durable_chunk_inventory();
    EXPECT_EQ(std::find(after.begin(), after.end(), layer), after.end());
    EXPECT_NE(std::find(after.begin(), after.end(), IVec3(0, 0, 0)), after.end());
    WorldStreamingState reopened;
    std::vector<IVec3> inventory;
    ASSERT_TRUE(service.load_world(reopened, path, errors, {}, nullptr, &inventory));
    const auto owner = reopened.find_chunk({0, 0, 0});
    ASSERT_NE(owner, nullptr);
    EXPECT_TRUE(owner->has_complete_water_state());
    const auto saved_retirement = reopened.find_chunk(layer);
    ASSERT_NE(saved_retirement, nullptr);
    EXPECT_FALSE(saved_retirement->has_simulation_authority());
    EXPECT_FALSE(saved_retirement->has_water_sim.load());
}
} // namespace
