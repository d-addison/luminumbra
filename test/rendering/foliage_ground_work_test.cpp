#include "../fixtures/TerrainFixtureParams.h"
#include "luminumbra_client/rendering/FoliageGroundWork.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/MarchingCubes.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;

TEST(FoliageGroundWork, DensityAgreesAtSharedWorldPositionsOnBothAxes) {
    const float side = static_cast<float>(CHUNK_SIZE_X);
    const auto column = [side](int x, int z) {
        FoliageScatterInput input;
        input.chunk_xz = {x, z};
        input.origin = {static_cast<float>(x) * side, 0, static_cast<float>(z) * side};
        input.extent_m = side;
        input.sample_density([](float wx, float wz) {
            return wx < 0 ? (wz < 0 ? .05f : .1f) : (wz < 0 ? .3f : .6f);
        });
        return input;
    };
    const auto sw = column(-1, -1);
    const auto se = column(0, -1);
    const auto nw = column(-1, 0);
    const auto ne = column(0, 0);
    for (int i = 0; i <= 16; ++i) {
        const float p = side * (static_cast<float>(i) / 16 - 1);
        EXPECT_FLOAT_EQ(sw.density_at(0, p), se.density_at(0, p));
        EXPECT_FLOAT_EQ(sw.density_at(p, 0), nw.density_at(p, 0));
    }
    EXPECT_FLOAT_EQ(sw.density_at(0, 0), ne.density_at(0, 0));
    EXPECT_LT(sw.density_at(-side, -side), sw.density_at(0, 0));
}

FoliageGroundRequest Request(std::uint64_t key = 1) {
    const float extent = static_cast<float>(CHUNK_SIZE_X);
    const std::vector<VoxelVertex> vertices{{{0, 4, 0}, {0, 1, 0}, 1},
                                            {{extent, 6, 0}, {0, 1, 0}, 1},
                                            {{0, 4, extent}, {0, 1, 0}, 1},
                                            {{extent, 6, extent}, {0, 1, 0}, 1}};
    auto payload = FoliageMeshPayload::copy(
        {-extent, static_cast<float>(key), extent}, vertices, {0, 2, 3, 0, 3, 1});
    return {{key, 7},
            {11, 7},
            {{-1, 1}, {-extent, 0, extent}, extent, 2, 0.5f},
            {{1, std::move(payload), {}}}};
}

// Grass used to grow on the river bed and stand out of the middle of the water.
TEST(FoliageGroundWork, NoGroundCoverStandsInARiver) {
    const auto cover = std::make_unique<GroundCover>();
    cover->cards.resize(1);
    cover->rows[0].keys.push_back({0, 1, 1.f, 1.f});
    cover->rows[0].total = 1;
    FoliageScatterInput column;
    column.extent_m = static_cast<float>(CHUNK_SIZE_X);
    column.density = 1;
    const auto grown = [&](float height = 20.0f) {
        std::pair<int, int> count{};
        const FoliagePlacement placement(column, cover.get(), 1.0f, nullptr);
        for (std::uint32_t i = 0; i < placement.count; ++i) {
            const auto card = placement.sample(column, i, [height](float, float) {
                return FoliageGroundSample{height, 0, .7f, true};
            });
            if (card.w > 0)
                ++(card.x < column.extent_m * .5f ? count.first : count.second);
        }
        return count;
    };
    const auto dry = grown();
    ASSERT_GT(dry.first, 10);
    ASSERT_GT(dry.second, 10);

    Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
    Chunk source(IVec3(0));
    source.current_water_resolution.store(16);
    source.has_water_sim.store(true);
    const auto set_water = [&](std::vector<float> levels) {
        source.water_level_data.assign(levels.begin(), levels.end());
        source.water_depth_mm.clear();
        for (float level : levels)
            source.water_depth_mm.push_back(level > SEA_LEVEL ? 1000 : 0);
        column.set_water(World::MarchingCubes::CaptureWaterSurface(world, source));
    };

    // One metre of water over the left half.
    std::vector<float> levels(256, SEA_LEVEL);
    for (std::size_t i = 0; i < levels.size(); ++i)
        if (i % 16 < 8)
            levels[i] = 21;
    set_water(std::move(levels));
    const auto wet = grown();
    EXPECT_EQ(wet.first, 0);
    EXPECT_GT(wet.second, dry.second / 2);

    // The same sheet at different triangle heights. A shallow film and the
    // low lip of the bank stay bare, but the higher ledge keeps every root.
    set_water(std::vector<float>(256, 20));
    EXPECT_EQ(grown(19.95f), std::make_pair(0, 0));
    EXPECT_EQ(grown(20.18f), std::make_pair(0, 0));
    EXPECT_EQ(grown(20.19f), dry);

    // A column without water keeps its old signature and every card.
    set_water(std::vector<float>(256, SEA_LEVEL));
    EXPECT_FALSE(column.water);
    EXPECT_EQ(grown(), dry);
}

TEST(FoliageGroundWork, SlopingWaterAndRoundedBanksMatchEmittedTrianglesAtEveryRoot) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.rivers_enabled = true;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    Systems::WaterSystem water(nullptr, &world);
    Chunk source(IVec3(0));
    source.current_water_resolution.store(8);
    source.has_water_sim.store(true);
    source.water_level_data.assign(64, 9.f);
    source.water_depth_mm.assign(64, 0);
    // A welded step, a notch, and a low drop where the rounded tip has no bank.
    for (int z = 1; z <= 4; ++z) {
        for (int x = 2; x <= 5; ++x) {
            if (x == 5 && z == 4)
                continue;
            const auto cell = static_cast<std::size_t>(z * 8 + x);
            source.water_level_data[cell] = x < 4 ? 8.f : 9.f;
            source.water_depth_mm[cell] = 500;
        }
    }
    source.water_level_data[10] = 8.25f;
    source.water_level_data[9] = 5;
    source.water_level_data[2] = 5;
    source.water_level_data[1] = 5;
    World::MarchingCubes::GenerateWaterMesh(water, world, source);
    ASSERT_FALSE(source.water_mesh_indices.empty());
    // Reuse the terrain ray query as an independent oracle over the actual
    // emitted positions and indices. Only the material gate needs adapting.
    auto vertices = source.water_mesh_vertices;
    for (auto& vertex : vertices)
        vertex.material_id = 1;
    const FoliageGroundMesh mesh(glm::vec3(0), vertices, source.water_mesh_indices);
    FoliageScatterInput column;
    column.extent_m = CHUNK_SIZE_X;
    column.density = 1;
    column.set_water(World::MarchingCubes::CaptureWaterSurface(world, source));
    ASSERT_TRUE(column.water);
    EXPECT_FLOAT_EQ(mesh.sample(8, 5).height, 8.5f);
    EXPECT_TRUE(column.submerged(7.9f, 8.25f, 5));
    EXPECT_FALSE(mesh.sample(4.1f, 2.1f).valid);
    EXPECT_FALSE(column.submerged(4.1f, 8.25f, 2.1f));
    EXPECT_TRUE(mesh.sample(3, 5).valid);

    GroundCover cover;
    cover.cards.resize(1);
    cover.rows[0].keys.push_back({0, 1, 1.f, 1.f});
    cover.rows[0].total = 1;
    const FoliagePlacement placement(column, &cover, 1);
    const auto ground = [](float, float) {
        return FoliageGroundSample{8.25f, 0, 1, true};
    };
    int wet = 0;
    for (std::uint32_t i = 0; i < placement.count; ++i) {
        const auto root = placement.terrain_sample(column, i, ground, nullptr);
        ASSERT_GT(root.w, 0);
        const auto hit = mesh.sample(root.x, root.z);
        const float level = hit.valid ? hit.height : SEA_LEVEL;
        ASSERT_NEAR(column.water->at(root.x / CHUNK_SIZE_X, root.z / CHUNK_SIZE_Z), level, 1e-5f)
            << i;
        const bool blocked = root.y <= level + .18f;
        ASSERT_EQ(placement.sample(column, i, ground).w == 0, blocked) << i;
        wet += blocked;
    }
    EXPECT_GT(wet, 0);
    EXPECT_LT(wet, static_cast<int>(placement.count));
}

TEST(FoliageGroundWork, WaterAcrossAColumnBoundaryReachesOnlyTheFirstBankCell) {
    for (int side : {8, 16, 32}) {
        SCOPED_TRACE(side);
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.rivers_enabled = true;
        Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
        const auto make = [&](int x, float level, int depth) {
            auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
            chunk->set_state(ChunkState::Ready);
            chunk->current_water_resolution.store(side);
            const auto count = static_cast<std::size_t>(side * side);
            chunk->water_level_data.assign(count, level);
            chunk->water_depth_mm.assign(count, depth);
            chunk->has_water_sim.store(true);
            EXPECT_TRUE(world.adopt_streamed_chunk(chunk));
            return chunk;
        };
        const auto bank = make(-1, 7.75f, 0);
        const auto river = make(0, 8.f, 500);
        const auto last = static_cast<std::size_t>(side - 1);
        const auto sheet = [&] {
            return World::MarchingCubes::CaptureWaterSurface(world, *bank);
        };
        // The outer corner continues the chosen sheet without welding to the river.
        const auto outer = 1.f - 1.f / static_cast<float>(side);
        const auto levels = sheet();
        ASSERT_EQ(levels.quads.size(), bank->water_depth_mm.size());
        EXPECT_FLOAT_EQ(levels.at(outer, 0), 8.f);
        EXPECT_FLOAT_EQ(levels.at(outer - .5f / static_cast<float>(side), 0), SEA_LEVEL);
        // A drop just beyond the inclusive limit must stay open.
        bank->water_level_data[last] = 7.749f;
        EXPECT_FLOAT_EQ(sheet().at(outer, 0), SEA_LEVEL);
        // The lower, nearer sheet wins over the higher one.
        bank->water_level_data[last] = 7.8f;
        river->water_level_data[0] = 7.75f;
        EXPECT_FLOAT_EQ(sheet().at(outer, 0), 7.75f);
        bank->water_depth_mm[last] = 51;
        EXPECT_FLOAT_EQ(sheet().at(outer, 0), 7.8f);
        bank->water_depth_mm[last] = 50;
        EXPECT_FLOAT_EQ(sheet().at(outer, 0), 7.75f);
    }
}

TEST(FoliageGroundWork, NarrowRiverBetweenCoarseCellCentresStillClearsTheBank) {
    struct River {
        void ComputeShapedHeightsAtPositions(const float*,
                                             const float*,
                                             std::size_t count,
                                             float* beds) const {
            std::fill_n(beds, count, 5.f);
        }
        float WaterLevelAt(float x, float) const {
            return x > 8 && x < 9 ? 5.4f : SEA_LEVEL;
        }
    };
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.rivers_enabled = true;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    Chunk source(IVec3(0));
    source.current_water_resolution.store(8);
    source.has_water_sim.store(true);
    source.water_depth_mm.resize(64);
    ASSERT_TRUE(ComputeConservativeWaterSeedDepths(source.water_depth_mm, IVec3(0), 8, River{}));
    for (int depth : source.water_depth_mm)
        source.water_level_data.push_back(5.f + static_cast<float>(depth) / 1000.f);
    FoliageScatterInput column;
    column.set_water(World::MarchingCubes::CaptureWaterSurface(world, source));
    ASSERT_TRUE(column.water);
    EXPECT_FLOAT_EQ(column.water->at(9.f / 16, 0.5f), 5.2f);
    EXPECT_FLOAT_EQ(column.water->at(7.f / 16, 0.5f), 5.2f);
    EXPECT_FLOAT_EQ(column.water->at(5.f / 16, 0.5f), SEA_LEVEL);
}

std::vector<glm::vec4> Synchronous(const FoliageGroundRequest& request) {
    std::vector<FoliageGroundMesh> queries;
    for (const auto& mesh : request.meshes)
        queries.emplace_back(mesh.payload->origin, mesh.payload->vertices, mesh.payload->indices);
    std::vector<glm::vec4> samples;
    for (std::uint32_t candidate = 0; candidate < FoliageGroundBuild::kCandidates; ++candidate) {
        const auto& chunk = request.chunk;
        const auto h0 =
            foliage_placement_hash(chunk.chunk_xz.x, chunk.chunk_xz.y, chunk.biome_id, candidate);
        const auto h1 = foliage_splitmix64(h0 ^ 0x2545F4914F6CDD1Dull);
        const float x = chunk.origin.x + foliage_hash_unit(h0) * chunk.extent_m;
        const float z = chunk.origin.z + foliage_hash_unit(h1) * chunk.extent_m;
        FoliageGroundSample sample{};
        sample.valid = false;
        for (const auto& query : queries) {
            const auto hit = query.sample(x, z);
            if (hit.valid && (!sample.valid || hit.height > sample.height)) {
                sample.height = hit.height;
                sample.slope = std::clamp(hit.slope, 0.0f, 1.0f);
                sample.moisture = 1.0f - sample.slope;
                sample.valid = true;
            }
        }
        samples.emplace_back(
            sample.height, sample.moisture, sample.slope, sample.valid ? 1.0f : 0.0f);
    }
    return samples;
}

TEST(FoliageGroundWork, WorkerSamplesMatchSynchronousBytesAndReuseImmutableQueries) {
    auto request = Request();
    // Multiple vertical meshes, invalid triangles and a footprint crossing the
    // column edge exercise hits and exact misses.
    const float extent = static_cast<float>(CHUNK_SIZE_X);
    std::vector<VoxelVertex> roof{
        {{0, 8, 0}, {0, 1, 0}, 1}, {{extent, 9, 0}, {0, 1, 0}, 1}, {{0, 8, extent}, {0, 1, 0}, 1}};
    request.meshes.push_back(
        {2, FoliageMeshPayload::copy({-extent, 0, extent}, roof, {0, 2, 1, 0, 999, 1}), {}});
    request.chunk.extent_m += 2;
    request.chunk.sample_density([](float x, float) { return x < 0 ? .05f : .6f; });
    const auto reference = Synchronous(request);
    // Mutating producer storage cannot affect either worker or sync snapshots.
    roof.clear();
    FoliageGroundBuild build(request);
    EXPECT_FALSE(build.ready());
    build.run();
    ASSERT_TRUE(build.ready());
    ASSERT_FALSE(build.failed);
    ASSERT_EQ(build.samples.size(), reference.size());
    EXPECT_EQ(
        std::memcmp(build.samples.data(), reference.data(), reference.size() * sizeof(glm::vec4)),
        0);
    EXPECT_TRUE(std::any_of(
        reference.begin(), reference.end(), [](const auto& sample) { return sample.w == 0; }));
    request.meshes = build.queries;
    FoliageGroundBuild reused(std::move(request));
    reused.run();
    ASSERT_FALSE(reused.failed);
    EXPECT_EQ(reused.queries.front().query, build.queries.front().query);
    EXPECT_EQ(
        std::memcmp(reused.samples.data(), reference.data(), reference.size() * sizeof(glm::vec4)),
        0);
}

TEST(FoliageGroundWork, QueryOnlyResultsReleasePayloadAfterLastInFlightOwner) {
    for (const bool invalidated : {false, true}) {
        auto resident = Request();
        const std::weak_ptr<const FoliageMeshPayload> payload = resident.meshes.front().payload;
        FoliageGroundQueue queue;
        queue.begin_frame();
        auto job = queue.enqueue(resident);
        ASSERT_TRUE(job);
        // Remesh/eviction may drop the resident owner while a job still needs it.
        resident.meshes.clear();
        EXPECT_FALSE(payload.expired());
        if (invalidated)
            queue.invalidate(resident.key.column);
        job->run();
        ASSERT_TRUE(job->ready());
        ASSERT_FALSE(job->failed);
        ASSERT_EQ(job->queries.size(), 1u);
        EXPECT_FALSE(job->queries.front().payload);
        const auto query = job->queries.front().query;
        ASSERT_TRUE(query);
        std::size_t consumed = 0;
        queue.poll([](const auto&) { return true; }, [&](auto&) { ++consumed; });
        EXPECT_EQ(consumed, invalidated ? 0u : 1u);
        EXPECT_FALSE(payload.expired()); // The executor still owns this work item.
        job.reset();
        EXPECT_TRUE(payload.expired());
        // A surviving query remains usable without the copied geometry.
        const auto hit = query->sample(-1.0f, static_cast<float>(CHUNK_SIZE_Z) + 1.0f);
        EXPECT_TRUE(hit.valid);
    }
}

TEST(FoliageGroundWork, QueueBoundsIncludeRunningAndUnconsumedCompletions) {
    FoliageGroundQueue queue;
    queue.begin_frame();
    std::vector<std::shared_ptr<FoliageGroundBuild>> jobs;
    for (std::size_t index = 0; index < FoliageGroundQueue::kPerFrame; ++index) {
        auto job = queue.enqueue(Request(index));
        ASSERT_TRUE(job);
        jobs.push_back(std::move(job));
    }
    EXPECT_FALSE(queue.enqueue(Request(100)));
    EXPECT_EQ(queue.stats().dispatched, FoliageGroundQueue::kPerFrame);
    queue.begin_frame();
    EXPECT_FALSE(queue.enqueue(Request(0))); // No duplicate pending footprint.
    for (std::size_t index = jobs.size(); index < FoliageGroundQueue::kInFlight; ++index) {
        auto job = queue.enqueue(Request(index));
        ASSERT_TRUE(job);
        jobs.push_back(std::move(job));
    }
    for (auto& job : jobs)
        job->run();
    queue.begin_frame();
    EXPECT_FALSE(queue.enqueue(Request(100))); // Ready results still own slots.
    std::size_t consumed = 0;
    queue.poll([](const auto&) { return true; }, [&](auto&) { ++consumed; });
    EXPECT_EQ(consumed, FoliageGroundQueue::kInFlight);
    EXPECT_EQ(queue.stats().completed, FoliageGroundQueue::kInFlight);
    EXPECT_EQ(queue.stats().max_age_frames, 2u);
    EXPECT_TRUE(queue.enqueue(Request(100)));
}

TEST(FoliageGroundWork, MeshSupportAndAbsentSupportEditsRejectAndPermitRerequest) {
    for (const bool mesh_edit : {false, true}) {
        FoliageGroundQueue queue;
        queue.begin_frame();
        auto request = Request();
        const auto job = queue.enqueue(request);
        ASSERT_TRUE(job);
        if (mesh_edit)
            ++request.version.mesh;
        else
            ++request.version.support;
        job->run();
        queue.begin_frame();
        std::size_t consumed = 0;
        queue.poll([&](const auto& input) { return input.version == request.version; },
                   [&](auto&) { ++consumed; });
        EXPECT_EQ(consumed, 0u);
        EXPECT_EQ(queue.stats().completed, 1u);
        EXPECT_EQ(queue.stats().stale_rejected, 1u);
        ASSERT_TRUE(queue.enqueue(request));
    }
    FoliageGroundQueue queue;
    queue.begin_frame();
    auto absent = Request();
    absent.meshes.clear();
    absent.version.mesh = 0;
    const auto job = queue.enqueue(absent);
    ASSERT_TRUE(job);
    queue.invalidate(absent.key.column); // Support appears, then disappears.
    EXPECT_FALSE(queue.enqueue(absent)); // Still charged while obsolete job runs.
    job->run();
    queue.begin_frame();
    queue.poll([](const auto&) { return true; },
               [](auto&) { ADD_FAILURE() << "stale support published"; });
    EXPECT_EQ(queue.stats().stale_rejected, 1u);
    EXPECT_TRUE(queue.enqueue(absent));
}

TEST(FoliageGroundWork, ExecutorRejectionsReleaseSlotsAndKeepAdmissionAttemptsBounded) {
    FoliageGroundQueue queue;
    queue.begin_frame();
    queue.withdraw({});
    EXPECT_EQ(queue.stats().dispatched, 0u);
    for (std::size_t index = 0; index < FoliageGroundQueue::kPerFrame; ++index) {
        auto job = queue.enqueue(Request(index));
        ASSERT_TRUE(job);
        std::weak_ptr<FoliageGroundBuild> retained = job;
        queue.withdraw(job);
        job.reset();
        EXPECT_TRUE(retained.expired());
    }
    EXPECT_EQ(queue.stats().dispatched, 0u);
    EXPECT_FALSE(queue.enqueue(Request(100)));
    queue.begin_frame();
    EXPECT_TRUE(queue.enqueue(Request(100)));
}

TEST(FoliageGroundWork, FinalOrderedBytesMatchFreshBuildForEveryCompletionOrder) {
    std::array<int, 3> order{0, 1, 2};
    std::array<std::vector<glm::vec4>, 3> fresh;
    for (std::size_t index = 0; index < fresh.size(); ++index)
        fresh[index] = Synchronous(Request(index));
    const auto hash = [](const auto& columns) {
        std::uint64_t value = Core::kFnv1a64HistoricalBasis;
        for (const auto& samples : columns) {
            const auto* bytes = reinterpret_cast<const unsigned char*>(samples.data());
            for (std::size_t index = 0; index < samples.size() * sizeof(glm::vec4); ++index) {
                value ^= bytes[index];
                value *= 1099511628211ull;
            }
        }
        return value;
    };
    const auto fresh_hash = hash(fresh);
    do {
        FoliageGroundQueue queue;
        queue.begin_frame();
        std::array<std::shared_ptr<FoliageGroundBuild>, 3> jobs;
        std::array<std::vector<glm::vec4>, 3> results;
        for (std::size_t index = 0; index < jobs.size(); ++index) {
            jobs[index] = queue.enqueue(Request(index));
            ASSERT_TRUE(jobs[index]);
        }
        for (const auto index : order) {
            jobs[static_cast<std::size_t>(index)]->run();
            queue.begin_frame();
            queue.poll(
                [](const auto&) { return true; },
                [&](auto& build) { results[build.input.key.column] = std::move(build.samples); });
        }
        for (std::size_t index = 0; index < fresh.size(); ++index) {
            ASSERT_EQ(results[index].size(), fresh[index].size());
            EXPECT_EQ(std::memcmp(results[index].data(),
                                  fresh[index].data(),
                                  fresh[index].size() * sizeof(glm::vec4)),
                      0);
        }
        EXPECT_EQ(hash(results), fresh_hash);
    } while (std::next_permutation(order.begin(), order.end()));
}
} // namespace
