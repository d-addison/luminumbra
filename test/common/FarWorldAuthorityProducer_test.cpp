#include "../fixtures/TerrainFixtureParams.h"
#include "../support/PersistenceFileOps.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_common/core/IoExecutor.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/WaterSeedInputs.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/systems/FarDensityJobs.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/FarLodStore.h"
#include "luminumbra_common/world/FarWorldAuthorityProducer.h"
#include "luminumbra_common/world/WorldStreamingState.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <latch>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {
Luminumbra::World::FarWorldAuthorityProducer::CaptureClock SourceCaptureClock() {
    return {[](const void*) noexcept -> std::uint64_t { return 0; }, nullptr, 1};
}

using namespace Luminumbra;
using Producer = World::FarWorldAuthorityProducer;
using Save = Persistence::WorldSaveService;

std::shared_ptr<World::FarVolumeMemoryPool> SourceMemory() {
    return std::make_shared<World::FarVolumeMemoryPool>(64u * 1024u * 1024u);
}
Producer::Limits Limits() {
    return {.index_records = 512,
            .copy_bytes = 1024u * 1024u,
            .query_columns = 64,
            .memory = SourceMemory()};
}
std::shared_ptr<Chunk> Edited(const IVec3& coords, float value = 1.0f) {
    auto chunk = std::make_shared<Chunk>(coords);
    constexpr std::size_t samples =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    chunk->sdf_data.assign(samples, value);
    chunk->mark_voxel_data_dirty();
    chunk->set_state(ChunkState::Idle);
    return chunk;
}
Producer::Images Copy(Producer& producer) {
    Producer::Images images;
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::None);
    return images;
}

std::shared_ptr<Chunk> WaterOwner(const IVec3& coords) {
    auto chunk = std::make_shared<Chunk>(coords);
    chunk->set_state(ChunkState::Idle);
    chunk->set_water_authority();
    chunk->current_water_resolution.store(4);
    chunk->water_bed_mm.assign(16, 0);
    chunk->water_depth_mm.assign(16, 0);
    return chunk;
}

struct QueryOwner {
    std::shared_ptr<Chunk> chunk;
    bool parked = false;
};
struct QueryReference {
    Producer::Error error = Producer::Error::None;
    std::vector<QueryOwner> owners;
};
QueryReference ReferenceQuery(const std::vector<QueryOwner>& owners,
                              std::span<const Save::AuthorityWindow> windows) {
    QueryReference result;
    // Independent full scan and sort, bounded by the fixture's owner count.
    for (const auto& owner : owners) {
        const auto& chunk = *owner.chunk;
        const auto state = chunk.get_state();
        const auto coords = chunk.get_coords();
        if (!chunk.has_simulation_authority() ||
            (state != ChunkState::Idle && state != ChunkState::Ready &&
             state != ChunkState::Meshing)) {
            continue;
        }
        if (std::any_of(windows.begin(), windows.end(), [&](const auto& window) {
                return coords.x >= window.min_chunk_x && coords.x <= window.max_chunk_x &&
                       coords.z >= window.min_chunk_z && coords.z <= window.max_chunk_z;
            })) {
            result.owners.push_back(owner);
        }
    }
    std::sort(result.owners.begin(), result.owners.end(), [](const auto& lhs, const auto& rhs) {
        const auto a = lhs.chunk->get_coords(), b = rhs.chunk->get_coords();
        return std::tuple{a.x, a.z, a.y} < std::tuple{b.x, b.z, b.y};
    });
    std::pair<int, int> water_column{};
    bool has_water_column = false;
    for (std::size_t item = 0; item < result.owners.size(); ++item) {
        const auto& chunk = *result.owners[item].chunk;
        const auto coords = chunk.get_coords();
        if (chunk.has_water_authority()) {
            const auto column = std::pair{coords.x, coords.z};
            if (has_water_column && water_column == column) {
                result.error = Producer::Error::WaterUnavailable;
                break;
            }
            water_column = column;
            has_water_column = true;
        }
        if (item == 2 * Producer::kSlots) {
            result.error = Producer::Error::IndexCapacity;
            break;
        }
    }
    return result;
}
void ExpectQueryImages(const Producer::Images& images, const QueryReference& reference) {
    ASSERT_EQ(reference.error, Producer::Error::None);
    ASSERT_EQ(images.size(), reference.owners.size());
    for (std::size_t item = 0; item < images.size(); ++item) {
        const auto& image = images[item];
        const auto& owner = reference.owners[item];
        const auto& chunk = *owner.chunk;
        EXPECT_EQ(image.coords, chunk.get_coords());
        EXPECT_EQ(image.parked, owner.parked);
        EXPECT_EQ(image.terrain_authority, chunk.has_terrain_authority());
        EXPECT_EQ(image.water_authority, chunk.has_water_authority());
        EXPECT_EQ(image.sdf.size(), image.terrain_authority ? chunk.sdf_data.size() : 0u);
        EXPECT_EQ(image.material.size(), image.terrain_authority ? chunk.material_data.size() : 0u);
        EXPECT_EQ(image.bed.size(), image.water_authority ? chunk.water_bed_mm.size() : 0u);
        EXPECT_EQ(image.depth.size(), image.water_authority ? chunk.water_depth_mm.size() : 0u);
        if (image.terrain_authority) {
            EXPECT_TRUE(std::equal(
                image.sdf.begin(), image.sdf.end(), chunk.sdf_data.begin(), chunk.sdf_data.end()));
            EXPECT_TRUE(std::equal(image.material.begin(),
                                   image.material.end(),
                                   chunk.material_data.begin(),
                                   chunk.material_data.end()));
        }
        if (image.water_authority) {
            EXPECT_EQ(image.water_resolution, 4);
            EXPECT_TRUE(std::equal(image.bed.begin(),
                                   image.bed.end(),
                                   chunk.water_bed_mm.begin(),
                                   chunk.water_bed_mm.end()));
            EXPECT_TRUE(std::equal(image.depth.begin(),
                                   image.depth.end(),
                                   chunk.water_depth_mm.begin(),
                                   chunk.water_depth_mm.end()));
        }
    }
}

// Exercise window unions through the public capture API, with an empty saved source.
struct QueryCapture {
    std::filesystem::path root = TestSupport::CreateUniqueTempDirectory("index_query_");
    ~QueryCapture() {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
    void Initialize(Producer& producer) const {
        WorldStreamingState empty;
        ASSERT_TRUE(Save{}.save_world(empty, root));
        const Save::AuthorityReadLimits reads{
            8192, 8192, 8192, 300000, 4194304, 16777216, 4194304, 16777216, 16777216};
        std::string error;
        ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
        ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
    }
    void Check(Producer& producer,
               const std::vector<QueryOwner>& owners,
               std::span<const Save::AuthorityWindow> windows) const {
        const auto reference = ReferenceQuery(owners, windows);
        const auto* previous = producer.capture();
        const auto previous_serial = previous ? previous->serial : 0;
        ASSERT_TRUE(producer.request_capture(windows));
        EXPECT_EQ(producer.pump_capture(1), 1u);
        ASSERT_EQ(producer.capture_status().error, reference.error);
        if (reference.error != Producer::Error::None) {
            EXPECT_EQ(producer.capture(), previous);
            return;
        }
        producer.pump_capture(std::numeric_limits<std::uint64_t>::max());
        ASSERT_EQ(producer.capture_status().error, Producer::Error::None);
        ASSERT_TRUE(producer.capture_status().latest_ready);
        ASSERT_NE(producer.capture(), nullptr);
        EXPECT_GT(producer.capture()->serial, previous_serial);
        ExpectQueryImages(producer.capture()->published, reference);
    }
};

void RunParkedCeiling(std::size_t parked_bytes_limit) {
    Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    world.set_durable_residency(true);
    world.set_parked_bytes_limit(parked_bytes_limit);
    world.debug_set_streaming_radius_cap(1);
    Producer producer(
        {.index_records = Producer::kMaxIndexRecords,
         .copy_bytes = 4u * 1024u * 1024u,
         .query_columns = 300000,
         .memory = std::make_shared<World::FarVolumeMemoryPool>(512u * 1024u * 1024u)});
    ASSERT_TRUE(world.set_far_world_authority_changes(producer.changes()));
    const std::array<Save::AuthorityWindow, 5> windows{{{-500, -499, -500, -497},
                                                        {-500, -498, -499, -496},
                                                        {-500, -499, -500, -497},
                                                        {-500, -20, -500, -500},
                                                        {600, 603, 600, 603}}};
    ASSERT_TRUE(producer.set_wanted(windows));
    entt::registry registry;
    constexpr auto attempts_limit = Producer::kMaxIndexRecords + 4096;
    std::size_t attempts = 0;
    while (attempts < attempts_limit) {
        const auto resident = world.snapshot_streamed_chunks().size();
        ASSERT_LE(resident, World::kStreamingMaxActiveChunks);
        const auto room = World::kStreamingMaxActiveChunks - resident;
        const auto batch = std::min({std::size_t{4096}, room, attempts_limit - attempts});
        if (batch == 0) {
            break;
        }
        for (std::size_t item = 0; item < batch; ++item) {
            const auto sequence = attempts++;
            const IVec3 coords{
                static_cast<int>(sequence / 512) - 500, 0, static_cast<int>(sequence % 512) - 500};
            auto chunk = WaterOwner(coords);
            chunk->mark_water_state_dirty();
            ASSERT_EQ(chunk->estimated_sim_bytes(), 128u);
            chunk->set_state(ChunkState::Loading);
            ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        }
        // Keep water-only fixtures out of terrain meshing before the eviction pass.
        const auto pending = world.snapshot_streamed_chunks();
        for (const auto& chunk : pending) {
            if (chunk->has_water_authority()) {
                chunk->set_state(ChunkState::Loading);
            }
        }
        // Four updates reach the ordinary eviction cadence; no wall clock oracle.
        for (int frame = 0; frame < 4; ++frame) {
            if (frame == 3) {
                for (const auto& chunk : pending) {
                    if (chunk->has_water_authority()) {
                        chunk->set_state(ChunkState::Idle);
                    }
                }
            }
            world.update(registry, Vec3(32008.0f, 8.0f, 32008.0f), nullptr);
            world.wait_for_streaming_jobs();
        }
    }
    ASSERT_GT(attempts, World::kMaxParkedChunks);
    const auto status = world.parking_status();
    EXPECT_LE(status.parked_count, World::kMaxParkedChunks);
    EXPECT_EQ(status.parked_count, World::kMaxParkedChunks);
    const auto parked = world.snapshot_parked_chunks();
    const auto resident = world.snapshot_streamed_chunks();
    EXPECT_LE(parked.size() + resident.size(), Producer::kMaxIndexRecords);
    EXPECT_TRUE(world.persistence_save_requested() || status.blocked_dirty > 0);
    EXPECT_GT(status.blocked_dirty, 0u);
    ASSERT_TRUE(producer.set_wanted(windows));
    producer.changes()->notify({-500, 0, -500}, World::FarWorldAuthorityChange::Water);
    EXPECT_TRUE(producer.tick().tiles.test(0));
    std::vector<QueryOwner> owners;
    owners.reserve(parked.size() + resident.size());
    for (const auto& chunk : parked) {
        owners.push_back({chunk, true});
    }
    for (const auto& chunk : resident) {
        owners.push_back({chunk, false});
    }
    // The thin window spans the initial parked batches and the refused resident batches.
    const auto mixed = ReferenceQuery(owners, {&windows[3], 1});
    EXPECT_TRUE(std::any_of(
        mixed.owners.begin(), mixed.owners.end(), [](const auto& owner) { return owner.parked; }));
    EXPECT_TRUE(std::any_of(
        mixed.owners.begin(), mixed.owners.end(), [](const auto& owner) { return !owner.parked; }));
    for (const auto& window : windows) {
        Producer::Images images;
        ASSERT_EQ(producer.copy_published(window, images), Producer::Error::None);
        ExpectQueryImages(images, ReferenceQuery(owners, {&window, 1}));
    }
    QueryCapture capture;
    capture.Initialize(producer);
    capture.Check(producer, owners, windows);
    if (parked_bytes_limit == World::kDefaultParkedBytesLimit) {
        Systems::WaterSystem water(nullptr, &world);
        world.SetWaterSystem(&water);
        world.clear_persistence_save_request();
        const auto generated = world.water_columns_generated();
        EXPECT_EQ(world.resolve_water_column({700, 0, 700}), nullptr);
        EXPECT_EQ(world.parking_status().parked_count, status.parked_count);
        EXPECT_EQ(world.water_columns_generated(), generated);
        EXPECT_TRUE(world.persistence_save_requested());
        EXPECT_FALSE(world.has_water_column_reservation(Chunk::calculate_id({700, 0, 700})));
        world.SetWaterSystem(nullptr);
    }
}

TEST(FarWorldAuthorityProducer, ParkedCeilingDefaultByteLimit) {
    RunParkedCeiling(World::kDefaultParkedBytesLimit);
}
TEST(FarWorldAuthorityProducer, ParkedCeilingUnlimitedBytes) {
    RunParkedCeiling(0);
}
TEST(FarWorldAuthorityProducer, ParkedCeilingAboveDefaultBytes) {
    RunParkedCeiling(4 * World::kDefaultParkedBytesLimit);
}

TEST(FarWorldAuthorityProducer, IndexQueryMatchesFullScanAcrossWindowUnionsAndErrors) {
    Producer producer(
        {.index_records = 8192,
         .copy_bytes = 64u * 1024u * 1024u,
         .query_columns = 300000,
         .memory = std::make_shared<World::FarVolumeMemoryPool>(128u * 1024u * 1024u)});
    std::vector<QueryOwner> owners;
    const auto add = [&](const std::shared_ptr<Chunk>& chunk, bool parked) {
        producer.changes()->membership(chunk, parked, true);
        owners.push_back({chunk, parked});
    };
    for (int x = 0; x < 80; ++x) {
        for (int z = 0; z < 50; ++z) {
            add(WaterOwner({3 * x - 120, 0, 5 * z - 125}), (x + z) % 2 == 0);
        }
        if (x % 10 == 0) {
            add(Edited({3 * x - 120, -2, 0}), false);
            add(Edited({3 * x - 120, 2, 0}), true);
        }
    }
    for (const int x : {Chunk::kPackedMinXz, Chunk::kPackedMaxXz}) {
        for (const int z : {Chunk::kPackedMinXz, Chunk::kPackedMaxXz}) {
            add(WaterOwner({x, 0, z}), true);
        }
    }
    add(WaterOwner({300, -1, 300}), false);
    add(WaterOwner({300, 1, 300}), true);
    QueryCapture capture;
    capture.Initialize(producer);
    std::vector<std::vector<Save::AuthorityWindow>> requests{
        {{-120, -120, -125, -125}},
        {{-120, -114, -125, -115}, {-117, -111, -120, -110}, {-120, -114, -125, -115}},
        {{-30, 30, -30, 30}, {-3, 3, -5, 5}},
        {{-120, -117, -125, -120}, {-117, -114, -120, -115}},
        {{200, 210, 200, 210}},
        {{-1000, 1000, 0, 0}},
        {{0, 0, -1000, 1000}},
        {{-120, 117, -125, 120}},
        {{300, 300, 300, 300}},
        {{-120, 117, -125, 120}, {300, 300, 300, 300}},
        {{300, 300, 300, 300}, {-120, 117, -125, 120}},
        {{Chunk::kPackedMinXz, Chunk::kPackedMinXz, Chunk::kPackedMinXz, Chunk::kPackedMinXz}},
        {{Chunk::kPackedMaxXz, Chunk::kPackedMaxXz, Chunk::kPackedMaxXz, Chunk::kPackedMaxXz}},
        {{Chunk::kPackedMinXz, Chunk::kPackedMinXz, Chunk::kPackedMaxXz, Chunk::kPackedMaxXz}},
        {{Chunk::kPackedMaxXz, Chunk::kPackedMaxXz, Chunk::kPackedMinXz, Chunk::kPackedMinXz}}};
    std::uint32_t random = 0x1821u;
    const auto next = [&random] {
        random = random * 1664525u + 1013904223u;
        return random;
    };
    // Fixed seed, at most 512 windows in each of 32 generated requests.
    for (std::size_t request = 0; request < 32; ++request) {
        std::vector<Save::AuthorityWindow> windows;
        const auto count = request == 31 ? Producer::kSlots : 1 + request % 8;
        for (std::size_t slot = 0; slot < count; ++slot) {
            const int x = static_cast<int>(next() % 260) - 130;
            const int z = static_cast<int>(next() % 260) - 130;
            windows.push_back(
                {x, x + static_cast<int>(next() % 12), z, z + static_cast<int>(next() % 12)});
        }
        requests.push_back(std::move(windows));
    }
    for (const auto& windows : requests) {
        SCOPED_TRACE(&windows - requests.data());
        capture.Check(producer, owners, windows);
        for (const auto& window : windows) {
            const auto reference = ReferenceQuery(owners, {&window, 1});
            Producer::Images images;
            EXPECT_EQ(producer.copy_published(window, images), reference.error);
            if (reference.error == Producer::Error::None) {
                ExpectQueryImages(images, reference);
            }
        }
    }
}

TEST(FarWorldAuthorityProducer, IndexWorkVisitsOnlyWindowRecordsAndBoundedLandings) {
    Producer producer(
        {.index_records = 50000,
         .copy_bytes = 4u * 1024u * 1024u,
         .query_columns = 300000,
         .memory = std::make_shared<World::FarVolumeMemoryPool>(128u * 1024u * 1024u)});
    std::vector<QueryOwner> owners;
    owners.reserve(50000);
    for (int x = 0; x < 250; ++x) {
        for (int z = 0; z < 200; ++z) {
            auto chunk = WaterOwner({x, 0, z});
            producer.changes()->membership(chunk, false, true);
            owners.push_back({chunk, false});
        }
    }
    QueryCapture capture;
    capture.Initialize(producer);
    const std::array<Save::AuthorityWindow, 8> disjoint{{{1, 4, 1, 4},
                                                         {10, 13, 10, 13},
                                                         {30, 33, 30, 33},
                                                         {50, 53, 50, 53},
                                                         {70, 73, 70, 73},
                                                         {90, 93, 90, 93},
                                                         {110, 113, 110, 113},
                                                         {130, 133, 130, 133}}};
    const std::array<Save::AuthorityWindow, 3> singles{
        {{10, 13, 20, 23}, {10, 13, 300, 303}, {-20, 270, 100, 100}}};
    for (const auto& window : singles) {
        const auto before = producer.counters();
        Producer::Images images;
        ASSERT_EQ(producer.copy_published(window, images), Producer::Error::None);
        const auto reference = ReferenceQuery(owners, {&window, 1});
        ExpectQueryImages(images, reference);
        const auto after = producer.counters();
        const auto matched = reference.owners.size();
        const auto width = static_cast<std::uint64_t>(window.max_chunk_x - window.min_chunk_x + 1);
        EXPECT_LE(after.index_visited - before.index_visited, matched + width);
        EXPECT_GE(after.index_visited - before.index_visited, matched);
        EXPECT_EQ(after.query_items - before.query_items, matched);
        EXPECT_EQ(after.copied_records - before.copied_records, images.size());
        if (window.min_chunk_z == 20) {
            EXPECT_EQ(images.size(), 16u);
        }
        if (window.min_chunk_z == 300) {
            EXPECT_TRUE(images.empty());
        }
    }
    const auto before = producer.counters();
    capture.Check(producer, owners, disjoint);
    const auto after = producer.counters();
    constexpr std::uint64_t matched = 8 * 16;
    EXPECT_LE(after.index_visited - before.index_visited, matched + 8 * 4);
    EXPECT_GE(after.index_visited - before.index_visited, matched);
    EXPECT_EQ(after.query_items - before.query_items, matched);
    EXPECT_EQ(after.copied_records - before.copied_records, matched);
}

TEST(FarWorldAuthorityProducer, SourceWindowsRefuseInvalidCoordinatesWithoutReplacingOutput) {
    Save::AuthorityWindow window{7, 8, 9, 10};
    for (const World::FarVolumeTileKey key :
         {World::FarVolumeTileKey{0, 0, 0},
          World::FarVolumeTileKey{6, 0, 0},
          World::FarVolumeTileKey{1, std::numeric_limits<std::int64_t>::max(), 0},
          World::FarVolumeTileKey{1, 0, std::numeric_limits<std::int64_t>::min()},
          World::FarVolumeTileKey{5, 1023, 0}}) {
        EXPECT_FALSE(Producer::source_window(key, window));
        EXPECT_EQ(window.min_chunk_x, 7);
        EXPECT_EQ(window.max_chunk_x, 8);
        EXPECT_EQ(window.min_chunk_z, 9);
        EXPECT_EQ(window.max_chunk_z, 10);
    }
    ASSERT_TRUE(Producer::source_window({1, -1, -1}, window));
    EXPECT_EQ(window.min_chunk_x, -33);
    EXPECT_EQ(window.max_chunk_x, 0);
    EXPECT_EQ(window.min_chunk_z, -33);
    EXPECT_EQ(window.max_chunk_z, 0);
}

TEST(FarWorldAuthorityProducer, ControlsRequireAdmissionAndReleaseOnConstructionFailure) {
    auto limits = Limits();
    limits.memory.reset();
    EXPECT_THROW(Producer{limits}, World::FarVolumeMemoryRefused);
    limits.memory = SourceMemory();
    { Producer complete(limits); }
    const auto construction_attempts = limits.memory->attempts();
    EXPECT_GE(construction_attempts, 4u + Producer::kSlots);
    EXPECT_EQ(limits.memory->used(), 0u);
    // Owner, Impl, state, every reserved index node and the change-sink control.
    for (std::uint64_t attempt = 0; attempt < construction_attempts; ++attempt) {
        limits.memory = SourceMemory();
        limits.memory->RefuseAttemptsFrom(attempt);
        EXPECT_THROW(Producer{limits}, World::FarVolumeMemoryRefused);
        EXPECT_EQ(limits.memory->used(), 0u);
    }
    limits.memory = SourceMemory();
    std::shared_ptr<World::FarWorldAuthorityChanges> changes;
    {
        Producer producer(limits);
        changes = producer.changes();
        EXPECT_GT(limits.memory->used(), sizeof(Producer));
    }
    EXPECT_GT(limits.memory->used(), 0u);
    changes.reset();
    EXPECT_EQ(limits.memory->used(), 0u);
}

TEST(FarWorldAuthorityProducer, InvalidControlTokensAndAllocationSizesCannotBypassAdmission) {
    auto limits = Limits();
    World::FarVolumeMemoryLease short_control(*limits.memory);
    ASSERT_TRUE(short_control.TryCharge(sizeof(Producer) - 1));
    EXPECT_THROW((Producer{limits, std::move(short_control)}), World::FarVolumeMemoryRefused);
    EXPECT_EQ(limits.memory->used(), 0u);
    const auto other = SourceMemory();
    World::FarVolumeMemoryLease foreign_control(*other);
    ASSERT_TRUE(foreign_control.TryCharge(sizeof(Producer)));
    EXPECT_THROW((Producer{limits, std::move(foreign_control)}), World::FarVolumeMemoryRefused);
    EXPECT_EQ(other->used(), 0u);
    EXPECT_EQ(limits.memory->used(), 0u);
    World::FarVolumePoolAllocator<std::uint64_t> allocator(limits.memory);
    const auto attempts = limits.memory->attempts();
    EXPECT_THROW(allocator.allocate(std::numeric_limits<std::size_t>::max()),
                 World::FarVolumeMemoryRefused);
    EXPECT_EQ(limits.memory->attempts(), attempts);
    EXPECT_EQ(limits.memory->used(), 0u);
}

TEST(FarWorldAuthorityProducer, PoolAllocatorMovesKeepTheSourcePool) {
    using Allocator = World::FarVolumePoolAllocator<std::uint64_t>;
    const auto pool = SourceMemory();
    Allocator source(pool);
    const Allocator moved(std::move(source));
    // Allocator requirements: a moved-from allocator still equals its previous value.
    EXPECT_EQ(source.pool(), pool); // NOLINT(bugprone-use-after-move)
    EXPECT_TRUE(source == moved);   // NOLINT(bugprone-use-after-move)
    Allocator assigned;
    assigned = std::move(source);
    EXPECT_EQ(source.pool(), pool); // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(assigned.pool(), pool);
    {
        std::vector<std::uint64_t, Allocator> first(moved);
        first.resize(64);
        const auto charged = pool->used();
        EXPECT_GE(charged, 64u * sizeof(std::uint64_t));
        auto second = std::move(first);
        EXPECT_EQ(second.get_allocator().pool(), pool);
        EXPECT_EQ(first.get_allocator().pool(), pool); // NOLINT(bugprone-use-after-move)
        first.assign(8, 1u);                           // NOLINT(bugprone-use-after-move)
        EXPECT_GT(pool->used(), charged);
        std::vector<std::uint64_t, Allocator> third(Allocator{pool});
        third = std::move(second);
        EXPECT_EQ(third.size(), 64u);
    }
    // Every charge, including MSVC Debug container proxies in moved-from vectors, is released.
    EXPECT_EQ(pool->used(), 0u);
}

TEST(FarWorldAuthorityProducer, RefusingPoolAdmitsOnlyContainerBookkeeping) {
    using Allocator = World::FarVolumePoolAllocator<std::uint64_t>;
    const auto pool = SourceMemory();
    // Refuse every admission. MSVC Debug container proxies are allocated during
    // construction and move but are never charged, so these operations still succeed.
    pool->RefuseAttemptsFrom(pool->attempts());
    {
        std::vector<std::uint64_t, Allocator> first{Allocator{pool}};
        auto second = std::move(first);
        std::vector<std::uint64_t, Allocator> third{Allocator{pool}};
        third = std::move(second);
        EXPECT_EQ(pool->used(), 0u);
        // Payload storage still requires admission.
        EXPECT_THROW(third.reserve(1), World::FarVolumeMemoryRefused);
        EXPECT_THROW(first.assign(8, 1u), // NOLINT(bugprone-use-after-move)
                     World::FarVolumeMemoryRefused);
        EXPECT_TRUE(third.empty());
    }
    EXPECT_EQ(pool->used(), 0u);
}

TEST(FarWorldAuthorityProducer, MembershipCapacityIsAdmittedBeforeAttachmentAndReusedOnClear) {
    auto limits = Limits();
    limits.index_records = 1;
    Producer producer(limits);
    const auto controls = limits.memory->used();
    EXPECT_GT(controls, sizeof(Producer));
    producer.changes()->membership(Edited({0, 0, 0}), false, true);
    EXPECT_EQ(limits.memory->used(), controls);
    auto images = Copy(producer);
    const auto retained = limits.memory->used();
    limits.memory->RefuseAttemptsFrom(limits.memory->attempts());
    const auto replacement = Edited({1, 0, 0});
    producer.changes()->membership(replacement, false, true);
    EXPECT_EQ(limits.memory->used(), retained);
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::IndexCapacity);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images[0].coords, (IVec3{0, 0, 0}));
    producer.changes()->clear();
    Producer::Images{}.swap(images);
    EXPECT_EQ(limits.memory->used(), controls);
    producer.changes()->membership(replacement, false, true);
    EXPECT_EQ(limits.memory->used(), controls);
    limits.memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    ASSERT_EQ(producer.copy_published({1, 1, 0, 0}, images), Producer::Error::None);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images[0].coords, (IVec3{1, 0, 0}));
    const auto retained_after_clear = limits.memory->used();
    limits.memory->RefuseAttemptsFrom(limits.memory->attempts());
    producer.changes()->membership(replacement, false, false);
    producer.changes()->membership(Edited({0, 0, 0}), false, true);
    EXPECT_EQ(limits.memory->used(), retained_after_clear);
    limits.memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    ASSERT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::None);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images[0].coords, (IVec3{0, 0, 0}));
}

TEST(FarWorldAuthorityProducer, EveryPublishedAllocationRefusesTransactionallyAndOutlivesOwner) {
    auto limits = Limits();
    Producer::Images images;
    std::uint64_t output_bytes = 0;
    {
        Producer producer(limits);
        auto chunk = Edited({0, 0, 0});
        chunk->material_data.assign(chunk->sdf_data.size(), 1);
        chunk->set_water_authority();
        chunk->current_water_resolution.store(4);
        chunk->water_bed_mm.assign(16, 1);
        chunk->water_depth_mm.assign(16, 2);
        producer.changes()->membership(chunk, false, true);
        images = Copy(producer);
        const auto retained = limits.memory->used();
        const auto* accepted = images.data();
        // Selection scratch, image capacity and all four terrain/water arrays.
        for (std::uint64_t attempt = 0; attempt < 6; ++attempt) {
            limits.memory->RefuseAttemptsFrom(limits.memory->attempts() + attempt);
            EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images),
                      Producer::Error::AllocationFailure);
            EXPECT_EQ(images.data(), accepted);
            EXPECT_EQ(limits.memory->used(), retained);
            limits.memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
        }
        ASSERT_EQ(images.size(), 1u);
        const auto& image = images[0];
        output_bytes = images.capacity() * sizeof(Producer::Image) +
                       image.sdf.capacity() * sizeof(float) + image.material.capacity() +
                       (image.bed.capacity() + image.depth.capacity()) * sizeof(std::int32_t);
    }
    EXPECT_EQ(limits.memory->used(), output_bytes);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images[0].depth[0], 2);
    Producer::Images{}.swap(images);
    EXPECT_EQ(limits.memory->used(), 0u);
}

TEST(FarWorldAuthorityProducer, FlagOffMembershipAndDirectNotificationsPreserveObservers) {
    Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    Producer producer(Limits());
    ASSERT_TRUE(world.set_far_world_authority_changes(producer.changes()));
    const std::array<Save::AuthorityWindow, 1> wanted{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer.set_wanted(wanted));
    unsigned voxel_calls = 0, water_calls = 0;
    world.SetVoxelEditObserver([&](const IVec3&) { ++voxel_calls; });
    world.SetWaterAuthorityObserver([&](const IVec3&) { ++water_calls; });
    auto chunk = Edited({0, 0, 0});
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    ASSERT_EQ(Copy(producer).size(), 1u);
    producer.tick();
    chunk->mark_voxel_data_dirty();
    auto dirty = producer.tick();
    EXPECT_TRUE(dirty.tiles.test(0));
    EXPECT_EQ(dirty.terrain, 1u);
    const auto voxel_revision = chunk->voxel_revision();
    for (unsigned repeat = 0; repeat < 3; ++repeat) {
        chunk->mark_water_state_dirty();
        world.sync_water_authority();
        dirty = producer.tick();
        EXPECT_TRUE(dirty.tiles.test(0));
        EXPECT_GE(dirty.water, 1u);
        EXPECT_EQ(chunk->voxel_revision(), voxel_revision);
    }
    EXPECT_EQ(water_calls, 3u);
    EXPECT_EQ(voxel_calls, 0u);
    EXPECT_FALSE(world.has_region_members(0, 0));
}

TEST(FarWorldAuthorityProducer, LoadingAndPendingBuffersCannotReplacePublishedAuthority) {
    Producer producer(Limits());
    auto parked = Edited({0, 0, 0}, 2.0f);
    auto live = Edited({0, 0, 0}, 3.0f);
    producer.changes()->membership(parked, true, true);
    live->set_state(ChunkState::Loading);
    live->pending_sdf_data = live->sdf_data;
    live->pending_generation_ready.store(true);
    producer.changes()->membership(live, false, true);
    auto images = Copy(producer);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_TRUE(images[0].parked);
    EXPECT_EQ(images[0].sdf[0], 2.0f);
    const std::array<Save::AuthorityWindow, 1> wanted{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer.set_wanted(wanted));
    producer.tick();
    live->set_state(ChunkState::Idle);
    producer.changes()->membership(live, false, true);
    images = Copy(producer);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_FALSE(images[0].parked);
    EXPECT_EQ(images[0].sdf[0], 3.0f);
    live->sdf_data[0] = 9.0f;
    EXPECT_EQ(images[0].sdf[0], 3.0f);
    producer.changes()->membership(live, false, false);
    EXPECT_TRUE(Copy(producer)[0].parked);
    parked->set_state(ChunkState::Loading);
    EXPECT_TRUE(Copy(producer).empty());
}

TEST(FarWorldAuthorityProducer, PublicationVisitsOnlyPotentialOwnersAndPromotesFirstEdit) {
    Producer producer(Limits());
    const Save::AuthorityWindow window{0, 7, 0, 7};
    auto edited = Edited({1, 0, 1});
    edited->mark_sdf_generated_current_params();
    auto wet = std::make_shared<Chunk>(IVec3{6, 0, 6});
    wet->set_state(ChunkState::Idle);
    for (int x = 0; x < 8; ++x) {
        for (int z = 0; z < 8; ++z) {
            for (int y = 0; y < 8; ++y) {
                const IVec3 coords{x, y, z};
                auto chunk = coords == edited->get_coords() ? edited
                             : coords == wet->get_coords()  ? wet
                                                            : std::make_shared<Chunk>(coords);
                producer.changes()->membership(chunk, y != 0, true);
            }
        }
    }
    Producer::Images images;
    ASSERT_EQ(producer.copy_published(window, images), Producer::Error::None);
    EXPECT_TRUE(images.empty());
    EXPECT_EQ(producer.counters().index_visited, 0u);
    // No wanted windows yet. Both first edits must still reach a later snapshot.
    edited->mark_voxel_data_dirty();
    wet->current_water_resolution.store(4);
    wet->water_bed_mm.assign(16, 0);
    wet->water_depth_mm.assign(16, 12);
    wet->publish_water_state();
    ASSERT_EQ(producer.copy_published(window, images), Producer::Error::None);
    ASSERT_EQ(images.size(), 2u);
    EXPECT_EQ(producer.counters().index_visited, 2u);
    EXPECT_EQ(images.front().coords, edited->get_coords());
    EXPECT_TRUE(images.front().terrain_authority);
    EXPECT_EQ(images.back().coords, wet->get_coords());
    EXPECT_TRUE(images.back().water_authority);
    producer.changes()->clear();
    producer.changes()->membership(wet, true, true);
    ASSERT_EQ(producer.copy_published(window, images), Producer::Error::None);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_TRUE(images.front().parked);
}

TEST(FarWorldAuthorityProducer, GeneratedLiveDataNeverOverridesParkedEditsOrPristine) {
    Producer producer(Limits());
    auto live = Edited({0, 0, 0});
    live->mark_sdf_generated_current_params();
    producer.changes()->membership(live, false, true);
    EXPECT_TRUE(Copy(producer).empty());
    auto parked = Edited({0, 0, 0}, 4.0f);
    producer.changes()->membership(parked, true, true);
    ASSERT_EQ(Copy(producer).size(), 1u);
    EXPECT_EQ(Copy(producer)[0].sdf[0], 4.0f);
    producer.changes()->membership(parked, true, false);
    EXPECT_TRUE(Copy(producer).empty());
}

TEST(FarWorldAuthorityProducer, PristineStreamingDoesNotInvalidatePublishedWindows) {
    Producer producer(Limits());
    Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    ASSERT_TRUE(world.set_far_world_authority_changes(producer.changes()));
    const std::array<Save::AuthorityWindow, 1> wanted{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer.set_wanted(wanted));
    producer.tick();
    // Inline generation covers insertion, SDF generation and publication,
    // all in a wanted column. None contributes to the authority image.
    world.dispatch_generation_jobs(std::vector<IVec3>{{0, 0, 0}});
    ASSERT_TRUE(Copy(producer).empty());
    const auto dirty = producer.tick();
    EXPECT_EQ(dirty.reason, Producer::CaptureReason::None);
    EXPECT_EQ(dirty.terrain, 0u);
    EXPECT_EQ(dirty.visited - dirty.terrain - dirty.water, 0u);
    EXPECT_TRUE(dirty.tiles.none());

    const auto residents = world.snapshot_streamed_chunks();
    ASSERT_EQ(residents.size(), 1u);
    const auto& live = residents.front();
    live->mark_sdf_generated_current_params();
    EXPECT_TRUE(producer.tick().tiles.none());
    // Keep the sink bound. Both acquiring and relinquishing ownership matter.
    live->mark_voxel_data_dirty();
    const auto edit = producer.tick();
    EXPECT_TRUE(edit.tiles.test(0));
    EXPECT_EQ(edit.reason, Producer::CaptureReason::Terrain);
    ASSERT_EQ(Copy(producer).size(), 1u);
    live->mark_sdf_generated_current_params();
    EXPECT_TRUE(producer.tick().tiles.test(0));
    EXPECT_TRUE(Copy(producer).empty());
    producer.changes()->membership(live, false, false);
    EXPECT_TRUE(producer.tick().tiles.none());
    producer.changes()->membership(Edited({0, 0, 0}), false, true);
    EXPECT_TRUE(producer.tick().tiles.test(0));
    producer.changes()->membership(live, false, true);
    const auto replacement = producer.tick();
    EXPECT_TRUE(replacement.tiles.test(0));
    EXPECT_EQ(replacement.reason, Producer::CaptureReason::Membership);
}

TEST(FarWorldAuthorityProducer, DirtyOverflowCoalescesAllWantedAndStaysBounded) {
    Producer producer(Limits());
    std::array<Save::AuthorityWindow, 512> wanted{};
    ASSERT_TRUE(producer.set_wanted(wanted));
    for (std::size_t change = 0; change < 513; ++change) {
        producer.changes()->notify({0, 0, 0}, World::FarWorldAuthorityChange::Water);
    }
    auto dirty = producer.tick();
    EXPECT_TRUE(dirty.overflow);
    EXPECT_EQ(dirty.reason, Producer::CaptureReason::Overflow);
    EXPECT_EQ(dirty.tiles.count(), 512u);
    EXPECT_EQ(dirty.visited, 512u);
    EXPECT_EQ(producer.counters().dirty_overflows, 1u);
    dirty = producer.tick();
    EXPECT_TRUE(dirty.tiles.none());
    EXPECT_EQ(dirty.visited, 0u);
    std::array<Save::AuthorityWindow, 513> excessive{};
    EXPECT_FALSE(producer.set_wanted(excessive));
    producer.changes()->notify({0, 0, 0}, World::FarWorldAuthorityChange::Terrain);
    EXPECT_EQ(producer.tick().tiles.count(), 512u);
}

TEST(FarWorldAuthorityProducer, TickVisitsOnlyChangesAndCopyVisitsOnlyRequestedColumn) {
    Producer producer(Limits());
    const std::array<Save::AuthorityWindow, 1> wanted{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer.set_wanted(wanted));
    for (int x = 0; x < 200; ++x) {
        producer.changes()->membership(Edited({x, 0, 0}), false, true);
    }
    producer.tick();
    const auto before = producer.counters();
    producer.changes()->notify({100, 0, 0}, World::FarWorldAuthorityChange::Water);
    EXPECT_EQ(producer.tick().visited, 0u);
    producer.changes()->notify({0, 0, 0}, World::FarWorldAuthorityChange::Water);
    EXPECT_EQ(producer.tick().visited, 1u);
    ASSERT_EQ(Copy(producer).size(), 1u);
    const auto after = producer.counters();
    EXPECT_EQ(after.tick_items - before.tick_items, 1u);
    EXPECT_EQ(after.query_items - before.query_items, 1u);
    EXPECT_EQ(after.copied_records - before.copied_records, 1u);
    EXPECT_GT(after.copied_bytes, before.copied_bytes);
    EXPECT_EQ(producer.tick().visited, 0u);
}

TEST(FarWorldAuthorityProducer, IndexCeilingIsIndependentOfWindowSlots) {
    for (const auto records :
         {Producer::kSlots + 1, Producer::kMaxIndexRecords, Producer::kMaxIndexRecords + 1}) {
        auto limits = Limits();
        limits.index_records = records;
        Producer producer(limits);
        Producer::Images images;
        const auto expected = records <= Producer::kMaxIndexRecords
                                  ? Producer::Error::None
                                  : Producer::Error::InvalidLimits;
        EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), expected);
        std::array<Save::AuthorityWindow, Producer::kSlots + 1> windows{};
        EXPECT_FALSE(producer.set_wanted(windows));
    }
}

TEST(FarWorldAuthorityProducer, EnlargedIndexStillBoundsPublishedImageSelection) {
    auto limits = Limits();
    limits.index_records = 2 * Producer::kSlots + 1;
    limits.query_columns = limits.index_records;
    Producer producer(limits);
    for (std::size_t x = 0; x < limits.index_records; ++x) {
        auto chunk = std::make_shared<Chunk>(IVec3{static_cast<int>(x), 0, 0});
        chunk->set_state(ChunkState::Idle);
        chunk->set_water_authority();
        chunk->current_water_resolution.store(4);
        chunk->water_bed_mm.assign(16, 0);
        chunk->water_depth_mm.assign(16, 0);
        producer.changes()->membership(chunk, false, true);
    }
    Producer::Images images;
    ASSERT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::None);
    ASSERT_EQ(images.size(), 1u);
    const auto last = static_cast<int>(2 * Producer::kSlots);
    EXPECT_EQ(producer.copy_published({0, last, 0, 0}, images), Producer::Error::IndexCapacity);
    EXPECT_EQ(images.size(), 1u);
    // Exact selection capacity still succeeds.
    EXPECT_EQ(producer.copy_published({0, last - 1, 0, 0}, images), Producer::Error::None);
    EXPECT_EQ(images.size(), 2 * Producer::kSlots);
}

TEST(FarWorldAuthorityProducer, IndexAndCopyRefusalsPreserveOutput) {
    auto limits = Limits();
    limits.index_records = 1;
    Producer producer(limits);
    producer.changes()->membership(Edited({0, 0, 0}), false, true);
    auto images = Copy(producer);
    ASSERT_EQ(images.size(), 1u);
    producer.changes()->membership(Edited({1, 0, 0}), false, true);
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::IndexCapacity);
    EXPECT_EQ(images.size(), 1u);
    Producer small(
        {.index_records = 1, .copy_bytes = 1, .query_columns = 1, .memory = SourceMemory()});
    small.changes()->membership(Edited({0, 0, 0}), false, true);
    EXPECT_EQ(small.copy_published({0, 0, 0, 0}, images), Producer::Error::CopyLimit);
    EXPECT_EQ(images.size(), 1u);
    EXPECT_EQ(small.copy_published({1, 0, 0, 0}, images), Producer::Error::InvalidWindow);
    EXPECT_EQ(small.copy_published({0, 1, 0, 0}, images), Producer::Error::InvalidWindow);
    auto invalid_limits = Limits();
    invalid_limits.index_records = 0;
    Producer invalid(invalid_limits);
    EXPECT_EQ(invalid.copy_published({0, 0, 0, 0}, images), Producer::Error::InvalidLimits);
}

TEST(FarWorldAuthorityProducer, PartialAndAmbiguousWaterRefuseWhileDryIsOwned) {
    Producer producer(Limits());
    auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    chunk->set_state(ChunkState::Idle);
    chunk->set_water_authority();
    producer.changes()->membership(chunk, false, true);
    Producer::Images images;
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::WaterUnavailable);
    chunk->current_water_resolution.store(4);
    chunk->water_depth_mm.assign(16, 0);
    chunk->water_bed_mm.assign(16, 1000);
    ASSERT_EQ(Copy(producer).size(), 1u);
    EXPECT_TRUE(Copy(producer)[0].water_authority);
    chunk->water_depth_mm[0] = -1;
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::WaterUnavailable);
    chunk->water_depth_mm[0] = 0;
    chunk->current_water_resolution.store(3);
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::WaterUnavailable);
    chunk->current_water_resolution.store(4);
    chunk->water_bed_mm.pop_back();
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::WaterUnavailable);
    chunk->water_bed_mm.push_back(1000);
    auto other = Edited({0, 1, 0});
    other->set_water_authority();
    other->current_water_resolution.store(4);
    other->water_depth_mm.assign(16, 1);
    other->water_bed_mm.assign(16, 1000);
    producer.changes()->membership(other, false, true);
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::WaterUnavailable);
}

TEST(FarWorldAuthorityProducer, IndependentLayersKeepParkedWaterWithLiveTerrain) {
    Producer producer(Limits());
    auto live = Edited({0, 0, 0}, 8.0f);
    auto parked = Edited({0, 0, 0}, 2.0f);
    parked->set_water_authority();
    parked->current_water_resolution.store(4);
    parked->water_bed_mm.assign(16, 0);
    parked->water_depth_mm.assign(16, 3);
    producer.changes()->membership(parked, true, true);
    producer.changes()->membership(live, false, true);
    auto images = Copy(producer);
    ASSERT_EQ(images.size(), 2u);
    EXPECT_TRUE(images[0].terrain_authority);
    EXPECT_FALSE(images[0].water_authority);
    EXPECT_EQ(images[0].sdf[0], 8.0f);
    EXPECT_TRUE(images[1].water_authority);
    EXPECT_TRUE(images[1].parked);
    EXPECT_EQ(images[1].depth[0], 3);
    live->set_water_authority();
    live->current_water_resolution.store(4);
    live->water_bed_mm.assign(16, 1);
    live->water_depth_mm.assign(16, 4);
    images = Copy(producer);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images[0].depth[0], 4);
}

TEST(FarWorldAuthorityProducer, MalformedPublishedLayersRefuseWithoutReplacingImages) {
    Producer producer(Limits());
    auto chunk = Edited({0, 0, 0});
    producer.changes()->membership(chunk, false, true);
    auto images = Copy(producer);
    chunk->material_data.assign(1, 1);
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::AuthorityUnavailable);
    chunk->material_data.clear();
    chunk->sdf_data[0] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::AuthorityUnavailable);
    chunk->sdf_data.clear();
    EXPECT_EQ(producer.copy_published({0, 0, 0, 0}, images), Producer::Error::AuthorityUnavailable);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images[0].sdf[0], 1.0f);
    chunk->set_state(ChunkState::Unloading);
    EXPECT_TRUE(Copy(producer).empty());
    chunk->set_state(ChunkState::Unloaded);
    EXPECT_TRUE(Copy(producer).empty());
}

TEST(FarWorldAuthorityProducer, AttachmentIsBoundedAndClearDetachesOldChunks) {
    Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    auto first = Edited({0, 0, 0});
    ASSERT_TRUE(world.adopt_streamed_chunk(first));
    ASSERT_TRUE(world.adopt_streamed_chunk(Edited({1, 0, 0})));
    Producer producer(Limits());
    ASSERT_TRUE(world.set_far_world_authority_changes(producer.changes()));
    const std::array<Save::AuthorityWindow, 1> wanted{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer.set_wanted(wanted));
    Producer small({.index_records = 1,
                    .copy_bytes = 1024u * 1024u,
                    .query_columns = 1,
                    .memory = SourceMemory()});
    EXPECT_FALSE(world.set_far_world_authority_changes(small.changes()));
    ASSERT_EQ(Copy(producer).size(), 1u);
    world.clear_world(nullptr);
    EXPECT_TRUE(Copy(producer).empty());
    producer.tick();
    first->mark_voxel_data_dirty();
    EXPECT_EQ(producer.tick().visited, 0u);
}

TEST(FarWorldAuthorityProducer, MembershipReplacementAndParkingKeepBindings) {
    Producer producer(Limits());
    const std::array<Save::AuthorityWindow, 1> wanted{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer.set_wanted(wanted));
    auto first = Edited({0, 0, 0}, 1.0f);
    auto replacement = Edited({0, 0, 0}, 2.0f);
    producer.changes()->membership(first, false, true);
    producer.changes()->membership(first, true, true);
    producer.changes()->membership(replacement, false, true);
    producer.tick();
    first->mark_water_state_dirty();
    EXPECT_GT(producer.tick().visited, 0u);
    producer.changes()->membership(first, false, false);
    EXPECT_EQ(Copy(producer)[0].sdf[0], 2.0f);
    producer.changes()->membership(replacement, false, false);
    EXPECT_TRUE(Copy(producer)[0].parked);
    producer.changes()->membership(first, false, true);
    producer.changes()->membership(first, true, false);
    producer.tick();
    first->mark_voxel_data_dirty();
    EXPECT_EQ(producer.tick().terrain, 1u);
    EXPECT_FALSE(Copy(producer)[0].parked);
}

TEST(FarWorldAuthorityProducer, OwnsLegacySourceAndFailedReadCannotBecomeAbsence) {
    const auto root = TestSupport::CreateUniqueTempDirectory("authority_");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{root};
    WorldStreamingState state;
    ASSERT_TRUE(state.insert_chunk(Edited({0, 0, 0}, 7.0f)));
    ASSERT_TRUE(Save{}.save_world(state, root));
    Producer producer(Limits());
    const Save::AuthorityReadLimits limits{
        64, 128, 256, 256, 4194304, 16777216, 4194304, 16777216, 131072};
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, limits, error)) << error;
    auto result = producer.read_committed({0, 0, 0, 0}, limits);
    ASSERT_EQ(result.membership, Save::AuthorityMembership::Present);
    ASSERT_EQ(result.chunks.size(), 1u);
    EXPECT_EQ(result.generation, 0u);
    EXPECT_EQ(result.chunks[0]->sdf_data[0], 7.0f);
    EXPECT_FALSE(producer.admit_saved_source(root / "missing", limits, error));
    EXPECT_EQ(producer.read_committed({0, 0, 0, 0}, limits).membership,
              Save::AuthorityMembership::Present);
    std::filesystem::remove_all(root);
    EXPECT_EQ(producer.read_committed({0, 0, 0, 0}, limits).membership,
              Save::AuthorityMembership::Unavailable);
}
} // namespace

namespace {
class FarWorldSourceCaptureTest : public testing::Test {
protected:
    std::filesystem::path root = TestSupport::CreateUniqueTempDirectory("capture_");
    Producer::Limits source_limits = Limits();
    Producer producer{source_limits};
    Save::AuthorityReadLimits reads{
        64, 128, 256, 256, 4194304, 16777216, 4194304, 16777216, 131072};
    void SetUp() override {
        WorldStreamingState empty;
        ASSERT_TRUE(Save{}.save_world(empty, root));
        std::string error;
        ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
        ASSERT_TRUE(producer.configure_capture({reads, 3, SourceCaptureClock()}));
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
    void Request() {
        const std::array<Save::AuthorityWindow, 2> windows{{{0, 0, 0, 0}, {1, 1, 0, 0}}};
        ASSERT_TRUE(producer.request_capture(windows));
    }
};

TEST_F(FarWorldSourceCaptureTest, WorkerBatchesMatchSerialReceiptsAndPublication) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 1}, 2)));
    ASSERT_TRUE(disk.insert_chunk(Edited({65, 0, 1}, 3)));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    ASSERT_TRUE(producer.configure_capture({reads, 128, SourceCaptureClock()}));
    const std::array<Save::AuthorityWindow, 6> windows{{{65, 65, 1, 1},
                                                        {1, 1, 1, 1},
                                                        {33, 33, 1, 1},
                                                        {97, 97, 1, 1},
                                                        {129, 129, 1, 1},
                                                        {1, 1, 1, 1}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().latest_ready);
    const auto serial = producer.capture_progress();
    ASSERT_EQ(serial.reads, 5u);
    const auto reference = producer.capture()->committed;
    ASSERT_EQ(reference.chunks.size(), 2u);

    for (const auto seed : {0u, 42u}) {
        SCOPED_TRACE(seed);
        IoExecutor io;
        io.startup(seed);
        const auto* serving = producer.capture();
        ASSERT_TRUE(producer.request_capture(windows));
        ASSERT_EQ(producer.pump_capture(128, &io), 1u);
        EXPECT_EQ(producer.capture_progress().reads, 0u);
        EXPECT_EQ(producer.capture_progress().io_batches, 1u);
        io.shutdown();
        // Consume just one operation per frame. The worker has finished, but
        // publication and each receipt still follow the original tile order.
        std::size_t consumed = 0;
        for (unsigned step = 0; step < 100 && producer.capture_status().active; ++step) {
            EXPECT_EQ(producer.capture(), serving);
            if (consumed == Producer::kReadBatchWindows) {
                io.startup(seed);
                producer.pump_capture(128, &io);
                io.shutdown();
                ASSERT_EQ(producer.capture_progress().io_batches, 2u);
                ASSERT_EQ(producer.capture_progress().reads, consumed);
            }
            ASSERT_EQ(producer.pump_capture(1, &io), 1u);
            const auto progress = producer.capture_progress();
            if (progress.reads != consumed) {
                ASSERT_EQ(progress.reads, consumed + 1);
                EXPECT_EQ(progress.last_window.min_chunk_x, windows.at(consumed).min_chunk_x);
                ++consumed;
            }
        }
        ASSERT_TRUE(producer.capture_status().latest_ready);
        EXPECT_EQ(consumed, serial.reads);
        const auto progress = producer.capture_progress();
        EXPECT_EQ(progress.operations, serial.operations);
        EXPECT_EQ(progress.compressed_bytes, serial.compressed_bytes);
        EXPECT_EQ(progress.decoded_bytes, serial.decoded_bytes);
        const auto& actual = producer.capture()->committed;
        EXPECT_EQ(actual.generation, reference.generation);
        EXPECT_EQ(actual.source_identity, reference.source_identity);
        ASSERT_EQ(actual.members.size(), reference.members.size());
        for (std::size_t i = 0; i < actual.members.size(); ++i) {
            EXPECT_EQ(actual.members[i].region_x, reference.members[i].region_x);
            EXPECT_EQ(actual.members[i].membership, reference.members[i].membership);
        }
        ASSERT_EQ(actual.chunks.size(), reference.chunks.size());
        for (std::size_t i = 0; i < actual.chunks.size(); ++i) {
            EXPECT_EQ(actual.chunks[i]->get_id(), reference.chunks[i]->get_id());
            EXPECT_EQ(actual.chunks[i]->sdf_data, reference.chunks[i]->sdf_data);
        }
    }
}

TEST_F(FarWorldSourceCaptureTest, LoadingBatchSpendsRemainingBytesOnceAndStopsAtRefusal) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 1})));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    const std::array<Save::AuthorityWindow, 3> windows{{{1, 1, 1, 1}, {2, 2, 1, 1}, {3, 3, 1, 1}}};
    const auto single = producer.read_committed(windows.front(), reads);
    ASSERT_EQ(single.membership, Save::AuthorityMembership::Present);
    ASSERT_GT(single.compressed_bytes, 1u);
    ASSERT_GT(single.decoded_bytes, 1u);
    const auto baseline = source_limits.memory->used();
    for (const bool compressed : {true, false}) {
        auto limits = reads;
        if (compressed) {
            limits.compressed_total_bytes = single.compressed_bytes + 1;
            limits.compressed_member_bytes = single.compressed_bytes;
        } else {
            limits.decoded_total_bytes = single.decoded_bytes + 1;
            limits.decoded_member_bytes = single.decoded_bytes;
        }
        ASSERT_TRUE(producer.configure_capture({limits, 4, SourceCaptureClock()}));
        ASSERT_TRUE(producer.request_capture(windows));
        const auto before = Save::chunk_record_decode_count_for_testing();
        IoExecutor io;
        io.startup();
        producer.pump_loading_capture(128, io);
        io.shutdown();
        EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
        const auto progress = producer.capture_progress();
        EXPECT_EQ(progress.io_batches, 1u);
        EXPECT_EQ(progress.reads, 2u);
        EXPECT_LE(progress.compressed_bytes, limits.compressed_total_bytes);
        EXPECT_LE(progress.decoded_bytes, limits.decoded_total_bytes);
        EXPECT_EQ(Save::chunk_record_decode_count_for_testing(), before + 1);
        EXPECT_EQ(producer.capture(), nullptr);
        EXPECT_EQ(source_limits.memory->used(), baseline);
    }
}

TEST_F(FarWorldSourceCaptureTest, BatchStagingSharesPoolAndUnwindsOnWorkerRefusal) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* serving = producer.capture();
    ASSERT_NE(serving, nullptr);
    auto& pool = *source_limits.memory;
    const auto baseline = pool.used();
    IoExecutor io;
    io.startup();
    Request();
    ASSERT_EQ(producer.pump_capture(1, &io), 1u);
    {
        // Leave room for batch controls but less than one reader's path
        // scratch. No parser allocation may fall back to uncharged storage.
        World::FarVolumeMemoryLease overlap(pool);
        constexpr std::uint64_t remaining = 64 * 1024;
        ASSERT_GT(pool.limit() - pool.used(), remaining);
        ASSERT_TRUE(overlap.TryCharge(pool.limit() - pool.used() - remaining));
        const auto held = pool.used();
        ASSERT_EQ(producer.pump_capture(64, &io), 0u);
        io.shutdown();
        EXPECT_GT(pool.used(), held);
        EXPECT_LE(pool.peak(), pool.limit());
        EXPECT_EQ(producer.capture_progress().io_batches, 1u);
        producer.pump_capture(64, &io);
        EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
        EXPECT_EQ(producer.capture_progress().reads, 1u);
        EXPECT_EQ(producer.capture(), serving);
    }
    EXPECT_EQ(pool.used(), baseline);
}

TEST_F(FarWorldSourceCaptureTest, QueuedBatchCancellationSkipsDecodeAndAllowsFreshCapture) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0})));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    const auto before = Save::chunk_record_decode_count_for_testing();
    const auto baseline = source_limits.memory->used();
    IoExecutor io;
    io.startup();
    Request();
    {
        const Persistence::detail::SnapshotWriteOwnership writer;
        EXPECT_EQ(producer.pump_capture(64, &io), 1u);
        EXPECT_EQ(producer.capture_progress().io_batches, 1u);
        producer.cancel_capture();
    }
    io.shutdown();
    EXPECT_EQ(Save::chunk_record_decode_count_for_testing(), before);
    EXPECT_EQ(source_limits.memory->used(), baseline);
    EXPECT_EQ(producer.capture(), nullptr);
    io.startup();
    Request();
    producer.pump_loading_capture(64, io);
    io.shutdown();
    ASSERT_TRUE(producer.capture_status().latest_ready);
    EXPECT_EQ(producer.capture_progress().reads, 2u);
    EXPECT_EQ(producer.capture_progress().io_batches, 1u);
    EXPECT_EQ(Save::chunk_record_decode_count_for_testing(), before + 2);
    EXPECT_EQ(producer.capture()->committed.chunks.size(), 1u);
}

TEST_F(FarWorldSourceCaptureTest, RunningBatchCancellationStopsBeforeNextWindow) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0})));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    Request();
    const auto baseline = source_limits.memory->used();
    const auto before = Save::chunk_record_decode_count_for_testing();
    struct Gate {
        std::thread::id owner = std::this_thread::get_id();
        std::atomic<bool> observed{false};
        std::promise<std::thread::id> opened;
        std::latch release{1};
    } gate;
    static Gate* active = nullptr;
    active = &gate;
    Persistence::detail::set_file_read_observer_for_testing(
        +[](const std::filesystem::path&, bool opening) {
            if (opening && !active->observed.exchange(true)) {
                const auto thread = std::this_thread::get_id();
                active->opened.set_value(thread);
                if (thread != active->owner)
                    active->release.wait();
            }
        });
    IoExecutor io;
    io.startup();
    auto opened = gate.opened.get_future();
    EXPECT_EQ(producer.pump_capture(1, &io), 1u);
    const auto copied = source_limits.memory->used();
    std::uint64_t controls = 0;
    {
        const Persistence::detail::SnapshotWriteOwnership writer;
        EXPECT_EQ(producer.pump_capture(64, &io), 0u);
        controls = source_limits.memory->used() - copied;
        EXPECT_GT(controls, 0u);
    }
    if (opened.wait_for(std::chrono::seconds(5)) == std::future_status::ready) {
        EXPECT_NE(opened.get(), gate.owner);
    } else {
        ADD_FAILURE() << "No worker opened the saved source";
    }
    producer.cancel_capture();
    gate.release.count_down();
    io.shutdown();
    Persistence::detail::set_file_read_observer_for_testing(nullptr);
    active = nullptr;
    // The worker can release its decoded chunk without another frame pump.
    EXPECT_EQ(source_limits.memory->used(), baseline + controls);
    producer.fence_source_reads(true);
    EXPECT_EQ(Save::chunk_record_decode_count_for_testing(), before + 1);
    EXPECT_EQ(producer.capture_progress().reads, 0u);
    EXPECT_EQ(producer.capture(), nullptr);
    EXPECT_EQ(source_limits.memory->used(), baseline);
}

TEST_F(FarWorldSourceCaptureTest, MultiTileCaptureReadsEachTileWithinPerReadBounds) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 1}, 2)));
    ASSERT_TRUE(disk.insert_chunk(Edited({65, 0, 1}, 3)));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    auto bounded = reads;
    bounded.members = 1;
    ASSERT_TRUE(producer.configure_capture({bounded, 512, SourceCaptureClock()}));
    const std::array<Save::AuthorityWindow, 2> windows{{{1, 1, 1, 1}, {65, 65, 1, 1}}};
    // The old rectangle needs 65 columns and three evidence entries. Each
    // actual requested window needs just one of each; the middle is unrequested.
    ASSERT_GT(65u, source_limits.query_columns);
    ASSERT_GT(3u, bounded.members);
    ASSERT_TRUE(producer.request_capture(windows));
    std::uint64_t observed = 0;
    for (unsigned pump = 0; pump < 512; ++pump) {
        EXPECT_LE(producer.pump_capture(1), 1u);
        const auto progress = producer.capture_progress();
        if (progress.reads != observed) {
            EXPECT_EQ(progress.reads, observed + 1);
            EXPECT_LE(progress.last_columns, source_limits.query_columns);
            EXPECT_LE(progress.last_members, bounded.members);
            EXPECT_EQ(progress.last_window.min_chunk_x, windows[observed].min_chunk_x);
            observed = progress.reads;
        }
        ASSERT_EQ(producer.capture_status().error, Producer::Error::None);
        if (!producer.capture_status().active) {
            break;
        }
        EXPECT_EQ(producer.capture(), nullptr);
    }
    ASSERT_TRUE(producer.capture_status().latest_ready);
    EXPECT_EQ(observed, 2u);
    EXPECT_EQ(producer.capture_progress().columns, 2u);
    EXPECT_EQ(producer.capture_progress().members, 2u);
    ASSERT_NE(producer.capture(), nullptr);
    EXPECT_EQ(producer.capture()->committed.chunks.size(), 2u);
    EXPECT_EQ(producer.capture()->committed.members.size(), 2u);
}

TEST_F(FarWorldSourceCaptureTest, SingleRectangleEquivalenceForFittingCaptures) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 1}, 2)));
    ASSERT_TRUE(disk.insert_chunk(Edited({34, 0, 1}, 3)));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    Producer fitting({512, 4u * 1024u * 1024u, 8192, source_limits.memory});
    std::string error;
    ASSERT_TRUE(fitting.admit_saved_source(root, reads, error)) << error;
    ASSERT_TRUE(fitting.configure_capture({reads, 4, SourceCaptureClock()}));
    fitting.changes()->membership(Edited({2, 0, 2}, 4), false, true);
    fitting.changes()->membership(Edited({35, 0, 2}, 5), true, true);
    std::array<Save::AuthorityWindow, 2> windows{};
    ASSERT_TRUE(Producer::source_window({1, 0, 0}, windows[0]));
    ASSERT_TRUE(Producer::source_window({1, 1, 0}, windows[1]));
    for (std::size_t count = 1; count <= windows.size(); ++count) {
        SCOPED_TRACE(count);
        auto rectangle = windows[0];
        rectangle.max_chunk_x = windows[count - 1].max_chunk_x;
        // This is the pre-change single-rectangle authority oracle, using the
        // same admitted reader and the same owned volatile publication boundary.
        const auto before = fitting.read_committed(rectangle, reads);
        ASSERT_NE(before.membership, Save::AuthorityMembership::Unavailable) << before.error;
        Producer::Images published;
        ASSERT_EQ(fitting.copy_published(rectangle, published), Producer::Error::None);
        ASSERT_TRUE(fitting.request_capture({windows.data(), count}));
        fitting.pump_capture();
        fitting.pump_capture();
        ASSERT_TRUE(fitting.capture_status().latest_ready);
        const auto* after = fitting.capture();
        ASSERT_NE(after, nullptr);
        EXPECT_EQ(after->committed.generation, before.generation);
        EXPECT_EQ(after->committed.source_identity, before.source_identity);
        EXPECT_EQ(after->committed.membership, before.membership);
        ASSERT_EQ(after->committed.members.size(), before.members.size());
        for (std::size_t index = 0; index < before.members.size(); ++index) {
            const auto& expected = before.members[index];
            const auto& actual = after->committed.members[index];
            EXPECT_EQ(actual.region_x, expected.region_x);
            EXPECT_EQ(actual.region_z, expected.region_z);
            EXPECT_EQ(actual.generation, expected.generation);
            EXPECT_EQ(actual.membership, expected.membership);
        }
        ASSERT_EQ(after->committed.chunks.size(), before.chunks.size());
        for (std::size_t index = 0; index < before.chunks.size(); ++index) {
            EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*after->committed.chunks[index]),
                      Persistence::SerializeChunkRecordPayloadJson(*before.chunks[index]));
        }
        ASSERT_EQ(after->published.size(), published.size());
        for (std::size_t index = 0; index < published.size(); ++index) {
            const auto& expected = published[index];
            const auto& actual = after->published[index];
            EXPECT_EQ(actual.coords, expected.coords);
            EXPECT_EQ(actual.parked, expected.parked);
            EXPECT_EQ(actual.terrain_authority, expected.terrain_authority);
            EXPECT_EQ(actual.water_authority, expected.water_authority);
            EXPECT_EQ(actual.water_resolution, expected.water_resolution);
            EXPECT_EQ(actual.sdf, expected.sdf);
            EXPECT_EQ(actual.material, expected.material);
            EXPECT_EQ(actual.bed, expected.bed);
            EXPECT_EQ(actual.depth, expected.depth);
        }
        EXPECT_EQ(fitting.capture_progress().reads, count);
    }
}

TEST_F(FarWorldSourceCaptureTest, SourceChangeBetweenTileReadsRefusesAndKeepsTarget) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* accepted = producer.capture();
    ASSERT_NE(accepted, nullptr);
    const std::array<Save::AuthorityWindow, 2> windows{{{1, 1, 1, 1}, {65, 65, 1, 1}}};
    for (const bool readmit : {false, true}) {
        SCOPED_TRACE(readmit);
        std::string error;
        ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
        ASSERT_TRUE(producer.configure_capture({reads, 512, SourceCaptureClock()}));
        ASSERT_TRUE(producer.request_capture(windows));
        ASSERT_EQ(producer.pump_capture(2), 2u); // snapshot, then the first tile read
        ASSERT_EQ(producer.capture_progress().reads, 1u);
        ASSERT_TRUE(producer.capture_status().active);
        if (readmit) {
            ASSERT_TRUE(producer.refresh_saved_source(root, error)) << error;
        } else {
            WorldStreamingState replacement;
            ASSERT_TRUE(replacement.insert_chunk(Edited({65, 0, 1}, 9)));
            ASSERT_TRUE(Save{}.save_world(replacement, root));
            producer.pump_capture(512);
        }
        EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
        EXPECT_FALSE(producer.capture_read_error().empty());
        EXPECT_FALSE(producer.capture_status().active);
        EXPECT_FALSE(producer.capture_status().latest_ready);
        EXPECT_EQ(producer.capture(), accepted);
    }
}

TEST_F(FarWorldSourceCaptureTest, CancelMidCaptureUnwindsPartialTiles) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 1}, 2)));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* accepted = producer.capture();
    ASSERT_NE(accepted, nullptr);
    const auto baseline = source_limits.memory->used();
    const std::array<Save::AuthorityWindow, 2> windows{{{1, 1, 1, 1}, {65, 65, 1, 1}}};
    for (const std::uint64_t units : {2u, 5u, 10u}) {
        SCOPED_TRACE(units);
        ASSERT_TRUE(producer.configure_capture({reads, 512, SourceCaptureClock()}));
        ASSERT_TRUE(producer.request_capture(windows));
        ASSERT_EQ(producer.pump_capture(units), units);
        ASSERT_TRUE(producer.capture_status().active);
        ASSERT_GE(producer.capture_progress().reads, 1u);
        EXPECT_GT(source_limits.memory->used(), baseline);
        producer.cancel_capture();
        producer.cancel_capture();
        EXPECT_FALSE(producer.capture_status().active);
        EXPECT_FALSE(producer.capture_status().latest_ready);
        EXPECT_EQ(producer.capture(), accepted);
        EXPECT_EQ(source_limits.memory->used(), baseline);
    }
}

TEST_F(FarWorldSourceCaptureTest, AggregateBytesAndDeadlineSpanAllReads) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* accepted = producer.capture();
    ASSERT_NE(accepted, nullptr);
    const std::array<Save::AuthorityWindow, 2> windows{{{1, 1, 1, 1}, {2, 2, 1, 1}}};
    const auto single = producer.read_committed(windows[0], reads);
    ASSERT_NE(single.membership, Save::AuthorityMembership::Unavailable);
    ASSERT_GT(single.compressed_bytes, 0u);
    ASSERT_GT(single.decoded_bytes, 0u);
    const auto baseline = source_limits.memory->used();
    for (const bool compressed : {false, true}) {
        auto aggregate = reads;
        if (compressed) {
            aggregate.compressed_member_bytes = single.compressed_bytes;
            aggregate.compressed_total_bytes = single.compressed_bytes;
        } else {
            aggregate.decoded_member_bytes = single.decoded_bytes;
            aggregate.decoded_total_bytes = single.decoded_bytes;
        }
        ASSERT_TRUE(producer.configure_capture({aggregate, 4, SourceCaptureClock()}));
        // Each tile alone fits the complete aggregate allowance.
        for (const auto& window : windows) {
            EXPECT_NE(producer.read_committed(window, aggregate).membership,
                      Save::AuthorityMembership::Unavailable);
        }
        ASSERT_TRUE(producer.request_capture(windows));
        producer.pump_capture();
        producer.pump_capture();
        EXPECT_EQ(producer.capture_progress().reads, 1u);
        EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
        EXPECT_EQ(producer.capture(), accepted);
        EXPECT_EQ(source_limits.memory->used(), baseline);
    }
    std::uint64_t ticks = 0;
    const auto now = [](const void* context) noexcept {
        return *static_cast<const std::uint64_t*>(context);
    };
    ASSERT_TRUE(producer.configure_capture({reads, 4, {now, &ticks, 10}}));
    ASSERT_TRUE(producer.request_capture(windows));
    ASSERT_EQ(producer.pump_capture(2), 2u);
    ASSERT_EQ(producer.capture_progress().reads, 1u);
    ticks = 10;
    producer.pump_capture(512);
    EXPECT_EQ(producer.capture_status().error, Producer::Error::SourceReadExpired);
    EXPECT_EQ(producer.capture(), accepted);
    ASSERT_TRUE(producer.configure_capture({reads, 1, SourceCaptureClock()}));
    ASSERT_TRUE(producer.request_capture(windows));
    EXPECT_EQ(producer.pump_capture(0), 0u);
    ASSERT_EQ(producer.pump_capture(2), 2u);
    ASSERT_EQ(producer.capture_progress().reads, 1u);
    producer.pump_capture(512);
    EXPECT_EQ(producer.capture_status().error, Producer::Error::DeadlineExceeded);
    EXPECT_EQ(producer.capture(), accepted);
    EXPECT_EQ(source_limits.memory->used(), baseline);
    ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
}

TEST_F(FarWorldSourceCaptureTest, PartialAssemblyAllocationFailureUnwindsEveryMap) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* accepted = producer.capture();
    ASSERT_NE(accepted, nullptr);
    const auto baseline = source_limits.memory->used();
    const std::array<Save::AuthorityWindow, 2> windows{{{1, 1, 1, 1}, {65, 65, 1, 1}}};
    ASSERT_TRUE(producer.request_capture(windows));
    ASSERT_EQ(producer.pump_capture(2), 2u);
    ASSERT_EQ(producer.capture_progress().reads, 1u);
    source_limits.memory->RefuseAttemptsFrom(source_limits.memory->attempts());
    producer.pump_capture(1); // evidence-map admission after a successful read
    EXPECT_EQ(producer.capture_status().error, Producer::Error::AllocationFailure);
    EXPECT_FALSE(producer.capture_status().active);
    EXPECT_EQ(producer.capture(), accepted);
    EXPECT_EQ(source_limits.memory->used(), baseline);
    source_limits.memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
}

TEST_F(FarWorldSourceCaptureTest, PartialSecondMemberRefusesAndUnwindsFirstTile) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({65, 0, 1}, 2)));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* accepted = producer.capture();
    ASSERT_NE(accepted, nullptr);
    const auto baseline = source_limits.memory->used();
    const std::array<Save::AuthorityWindow, 2> windows{{{1, 1, 1, 1}, {65, 65, 1, 1}}};
    ASSERT_TRUE(producer.request_capture(windows));
    ASSERT_EQ(producer.pump_capture(2), 2u);
    ASSERT_EQ(producer.capture_progress().reads, 1u);
    // No reader retains an open file between pumps, including on Windows.
    std::filesystem::resize_file(Save::region_file_path(root, 2, 0), 1);
    producer.pump_capture(512);
    EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
    EXPECT_FALSE(producer.capture_status().active);
    EXPECT_EQ(producer.capture(), accepted);
    EXPECT_EQ(source_limits.memory->used(), baseline);
}

TEST_F(FarWorldSourceCaptureTest, CandidateAndReadRefusalsReleaseChargesAndPreserveServing) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* serving = producer.capture();
    ASSERT_NE(serving, nullptr);
    const auto& memory = source_limits.memory;
    const auto accepted_bytes = memory->used();
    Request();
    memory->RefuseAttemptsFrom(memory->attempts());
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::AllocationFailure);
    EXPECT_EQ(producer.capture(), serving);
    EXPECT_EQ(memory->used(), accepted_bytes);
    memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    Request();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().active);
    EXPECT_GT(memory->used(), accepted_bytes);
    const auto decodes = Save::chunk_record_decode_count_for_testing();
    // Permit the read's storage control, then refuse its path/parser workspace.
    memory->RefuseAttemptsFrom(memory->attempts() + 1);
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
    EXPECT_EQ(Save::chunk_record_decode_count_for_testing(), decodes);
    EXPECT_EQ(producer.capture(), serving);
    EXPECT_FALSE(producer.capture_status().active);
    EXPECT_EQ(memory->used(), accepted_bytes);
}

TEST_F(FarWorldSourceCaptureTest, RefusedSourceRefreshRemainsAnAdmissionFailure) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* serving = producer.capture();
    ASSERT_NE(serving, nullptr);
    const auto& memory = source_limits.memory;
    const auto accepted_bytes = memory->used();
    memory->RefuseAttemptsFrom(memory->attempts());
    std::string error;
    EXPECT_FALSE(producer.refresh_saved_source(root, error));
    EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
    EXPECT_EQ(producer.capture(), serving);
    EXPECT_FALSE(producer.capture_status().latest_ready);
    EXPECT_FALSE(producer.capture_read_error().empty());
    EXPECT_EQ(memory->used(), accepted_bytes);
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
    EXPECT_EQ(producer.capture(), serving);
    memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    ASSERT_TRUE(producer.refresh_saved_source(root, error)) << error;
    producer.pump_capture();
    producer.pump_capture();
    EXPECT_TRUE(producer.capture_status().latest_ready);
}

TEST_F(FarWorldSourceCaptureTest, ReadAdmissionAndEveryReservationUnwindWithoutReplacingSource) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0})));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    std::string error;
    const auto& memory = source_limits.memory;
    auto before = memory->attempts();
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    const auto admission_points = memory->attempts() - before;
    ASSERT_GT(admission_points, 3u);
    ASSERT_LT(admission_points, 128u);
    const auto admitted = memory->used();
    EXPECT_LT(admitted, 1024u * 1024u);
    for (std::uint64_t point = 0; point < admission_points; ++point) {
        SCOPED_TRACE(point);
        memory->RefuseAttemptsFrom(memory->attempts() + point);
        EXPECT_FALSE(producer.admit_saved_source(root, reads, error));
        EXPECT_LE(error.size(), 15u);
        EXPECT_EQ(memory->used(), admitted);
        memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    }
    before = memory->attempts();
    {
        const auto result = producer.read_committed({}, reads);
        ASSERT_EQ(result.membership, Save::AuthorityMembership::Present) << result.error;
        EXPECT_GT(memory->used(), admitted);
        EXPECT_LT(memory->used() - admitted, 1024u * 1024u);
    }
    const auto read_points = memory->attempts() - before;
    ASSERT_GT(read_points, 3u);
    ASSERT_LT(read_points, 128u);
    EXPECT_EQ(memory->used(), admitted);
    for (std::uint64_t point = 0; point < read_points; ++point) {
        SCOPED_TRACE(point);
        memory->RefuseAttemptsFrom(memory->attempts() + point);
        const auto result = producer.read_committed({}, reads);
        EXPECT_EQ(result.membership, Save::AuthorityMembership::Unavailable);
        EXPECT_LE(result.error.size(), 15u);
        EXPECT_TRUE(result.chunks.empty());
        EXPECT_EQ(memory->used(), admitted);
        memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    }
    EXPECT_EQ(producer.read_committed({}, reads).membership, Save::AuthorityMembership::Present);
}

TEST_F(FarWorldSourceCaptureTest, CommittedAliasesRetainTheirAdmissionAfterReaderDestruction) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0}, 7)));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    const auto memory = SourceMemory();
    auto configured = Limits();
    configured.memory = memory;
    std::shared_ptr<const Chunk> alias;
    {
        Producer owner(configured);
        std::string error;
        ASSERT_TRUE(owner.admit_saved_source(root, reads, error)) << error;
        auto result = owner.read_committed({}, reads);
        ASSERT_EQ(result.membership, Save::AuthorityMembership::Present) << result.error;
        ASSERT_EQ(result.chunks.size(), 1u);
        alias = result.chunks[0];
        result = {};
        EXPECT_GT(memory->used(), 0u);
    }
    EXPECT_GT(memory->used(), 0u);
    ASSERT_NE(alias, nullptr);
    EXPECT_EQ(alias->sdf_data[0], 7);
    alias.reset();
    EXPECT_EQ(memory->used(), 0u);
}

TEST_F(FarWorldSourceCaptureTest, ManyOrdinaryRecordsReuseScratchWithinSixtyFourMiB) {
    WorldStreamingState disk;
    std::uint64_t payload_bytes = 0;
    for (int x = 1; x <= 8; ++x) {
        for (int z = 1; z <= 8; ++z) {
            auto chunk = Edited({x, 0, z}, static_cast<float>(x * 8 + z));
            payload_bytes += Persistence::SerializeChunkRecordPayloadJson(*chunk).size();
            ASSERT_TRUE(disk.insert_chunk(chunk));
        }
    }
    constexpr std::uint64_t pool_bytes = 64u * 1024u * 1024u;
    ASSERT_GT(payload_bytes * 256, pool_bytes);
    for (const bool indexed : {false, true}) {
        SCOPED_TRACE(indexed);
        if (indexed) {
            Persistence::SaveTransaction transaction(root, 0, {}, Save::member_digest);
            ASSERT_TRUE(transaction.begin(nullptr));
            ASSERT_TRUE(Save{}.save_world(disk, root));
            ASSERT_TRUE(Save::finalize_indexed_envelope(root, nullptr));
            ASSERT_TRUE(transaction.commit(nullptr));
        } else {
            ASSERT_TRUE(Save{}.save_world(disk, root));
        }
        const auto memory = std::make_shared<World::FarVolumeMemoryPool>(pool_bytes);
        {
            Save::AuthorityWindowReader reader(memory);
            std::string error;
            ASSERT_TRUE(reader.admit(root, reads, error)) << error;
            const auto admitted = memory->used();
            for (int repeat = 0; repeat < 3; ++repeat) {
                {
                    const auto result = reader.read({1, 8, 1, 8}, reads);
                    ASSERT_EQ(result.membership, Save::AuthorityMembership::Present)
                        << result.error;
                    ASSERT_EQ(result.chunks.size(), 64u);
                    for (const auto& chunk : result.chunks) {
                        const auto coords = chunk->get_coords();
                        EXPECT_EQ(chunk->sdf_data.front(),
                                  static_cast<float>(coords.x * 8 + coords.z));
                    }
                    EXPECT_GT(memory->used(), admitted);
                }
                EXPECT_EQ(memory->used(), admitted);
                // The same member must validate and discard every out-of-window chunk.
                const auto absent = reader.read({20, 20, 20, 20}, reads);
                EXPECT_EQ(absent.membership, Save::AuthorityMembership::ProvenAbsent)
                    << absent.error;
                EXPECT_TRUE(absent.chunks.empty());
            }
            EXPECT_EQ(memory->used(), admitted);
            EXPECT_LT(memory->peak(), pool_bytes);
            EXPECT_EQ(memory->refusals(), 0u);
        }
        EXPECT_EQ(memory->used(), 0u);
    }
}

TEST_F(FarWorldSourceCaptureTest, OversizedRecordRefusesBeforeDecodeWithoutLeakingScratch) {
    const auto chunk = Edited({1, 0, 1});
    auto payload = Persistence::SerializeChunkRecordPayloadJson(*chunk);
    payload.insert(payload.size() - 1,
                   ",\"extension\":\"" + std::string(4u * 1024u * 1024u - 65536u, 'x') + "\"");
    ASSERT_LT(payload.size(), reads.decoded_member_bytes);
    const std::vector<Save::ContainerRecord> records{{chunk->get_id(), 0, 1, payload}};
    for (const bool indexed : {false, true}) {
        SCOPED_TRACE(indexed);
        if (indexed) {
            Persistence::SaveTransaction transaction(root, 0, {}, Save::member_digest);
            ASSERT_TRUE(transaction.begin(nullptr));
            ASSERT_TRUE(
                Save::upsert_container_records(Save::region_file_path(root, 0, 0), records));
            ASSERT_TRUE(Save::finalize_indexed_envelope(root, nullptr));
            ASSERT_TRUE(transaction.commit(nullptr));
        } else {
            ASSERT_TRUE(
                Save::upsert_container_records(Save::region_file_path(root, 0, 0), records));
        }
        std::string error;
        Save::AuthorityWindowReader unbound;
        ASSERT_TRUE(unbound.admit(root, reads, error)) << error;
        ASSERT_EQ(unbound.read({1, 1, 1, 1}, reads).membership, Save::AuthorityMembership::Present);
        const auto memory = SourceMemory();
        {
            Save::AuthorityWindowReader bounded(memory);
            const auto decodes = Save::chunk_record_decode_count_for_testing();
            if (indexed) {
                ASSERT_TRUE(bounded.admit(root, reads, error)) << error;
                const auto admitted = memory->used();
                const auto result = bounded.read({1, 1, 1, 1}, reads);
                EXPECT_EQ(result.membership, Save::AuthorityMembership::Unavailable);
                EXPECT_TRUE(result.chunks.empty());
                EXPECT_EQ(memory->used(), admitted);
            } else {
                EXPECT_FALSE(bounded.admit(root, reads, error));
                EXPECT_EQ(memory->used(), 0u);
            }
            EXPECT_EQ(Save::chunk_record_decode_count_for_testing(), decodes);
            EXPECT_GT(memory->refusals(), 0u);
        }
        EXPECT_EQ(memory->used(), 0u);
    }
}

TEST_F(FarWorldSourceCaptureTest, MemberScratchPeaksIgnoreDirectoryCreationOrder) {
    std::uint64_t admission_peak = 0;
    std::uint64_t read_peak = 0;
    std::string extension(464u * 1024u, 'x');
    std::uint32_t sequence = 0x12345678u;
    for (char& character : extension) {
        sequence = sequence * 1664525u + 1013904223u;
        character = static_cast<char>('a' + sequence % 26u);
    }
    for (const bool reverse : {false, true}) {
        SCOPED_TRACE(reverse);
        const auto save_root = root / (reverse ? "reverse" : "forward");
        WorldStreamingState empty;
        ASSERT_TRUE(Save{}.save_world(empty, save_root));
        for (int index = 0; index < 16; ++index) {
            const int rx = reverse ? 15 - index : index;
            const auto chunk = Edited({rx * 32 + 1, 0, 1});
            auto payload = Persistence::SerializeChunkRecordPayloadJson(*chunk);
            payload.insert(payload.size() - 1,
                           ",\"extension\":\"" +
                               extension.substr(0, (448u + static_cast<std::size_t>(rx)) * 1024u) +
                               "\"");
            const std::vector<Save::ContainerRecord> records{{chunk->get_id(), 0, 1, payload}};
            ASSERT_TRUE(
                Save::upsert_container_records(Save::region_file_path(save_root, rx, 0), records));
        }
        const auto memory = SourceMemory();
        {
            Save::AuthorityWindowReader reader(memory);
            std::string error;
            ASSERT_TRUE(reader.admit(save_root, reads, error)) << error;
            if (reverse) {
                EXPECT_EQ(memory->peak(), admission_peak);
            } else {
                admission_peak = memory->peak();
            }
            const auto result = reader.read({1, 481, 1, 1}, reads);
            ASSERT_EQ(result.membership, Save::AuthorityMembership::Present) << result.error;
            EXPECT_EQ(result.chunks.size(), 16u);
            EXPECT_LT(memory->peak(), 24u * 1024u * 1024u);
            if (reverse) {
                EXPECT_EQ(memory->peak(), read_peak);
            } else {
                read_peak = memory->peak();
            }
        }
        EXPECT_EQ(memory->used(), 0u);
    }
}

TEST_F(FarWorldSourceCaptureTest, PlainArraysAndEscapedStringsUseBoundedParserEnvelopes) {
    WorldStreamingState disk;
    const auto chunk = Edited({1, 0, 1});
    ASSERT_TRUE(disk.insert_chunk(chunk));
    for (const bool plain : {false, true}) {
        SCOPED_TRACE(plain);
        auto payload = plain ? Persistence::SerializeWorldStreamingStateSnapshotJson(disk)
                             : Persistence::SerializeChunkRecordPayloadJson(*chunk);
        if (!plain) {
            payload.insert(payload.size() - 1,
                           R"(,"extension":"\"\\)" + std::string(300u * 1024u, '{') + R"(")");
        }
        const std::vector<Save::ContainerRecord> records{{chunk->get_id(), 0, 1, payload}};
        ASSERT_TRUE(Save::upsert_container_records(Save::region_file_path(root, 0, 0), records));
        const auto memory = SourceMemory();
        {
            Save::AuthorityWindowReader reader(memory);
            std::string error;
            ASSERT_TRUE(reader.admit(root, reads, error)) << error;
            const auto before = memory->attempts();
            const auto result = reader.read({1, 1, 1, 1}, reads);
            ASSERT_EQ(result.membership, Save::AuthorityMembership::Present) << result.error;
            ASSERT_EQ(result.chunks.size(), 1u);
            EXPECT_EQ(result.chunks[0]->sdf_data, chunk->sdf_data);
            if (plain) {
                EXPECT_GE(memory->peak(), payload.size() * 256);
            } else {
                EXPECT_GT(payload.size() * 256, memory->limit());
                EXPECT_LT(memory->peak(), memory->limit());
            }
            const auto read_points = memory->attempts() - before;
            ASSERT_GT(read_points, 0u);
            ASSERT_LT(read_points, 128u);
            const auto accepted = memory->used();
            for (std::uint64_t point = 0; point < read_points; ++point) {
                SCOPED_TRACE(point);
                memory->RefuseAttemptsFrom(memory->attempts() + point);
                const auto refused = reader.read({1, 1, 1, 1}, reads);
                EXPECT_EQ(refused.membership, Save::AuthorityMembership::Unavailable);
                EXPECT_TRUE(refused.chunks.empty());
                EXPECT_EQ(memory->used(), accepted);
                EXPECT_EQ(result.chunks[0]->sdf_data, chunk->sdf_data);
                memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
            }
        }
        EXPECT_EQ(memory->used(), 0u);
    }
}

TEST_F(FarWorldSourceCaptureTest, PathAndRecordParserRefusalsLeaveNoRetainedStorage) {
    const auto& memory = source_limits.memory;
    const auto admitted = memory->used();
    EXPECT_GT(admitted, 0u);
    std::string error;
    EXPECT_FALSE(
        producer.admit_saved_source(std::filesystem::path(std::string(32769, 'a')), reads, error));
    EXPECT_EQ(memory->used(), admitted);
    EXPECT_EQ(producer.read_committed({}, reads).membership,
              Save::AuthorityMembership::ProvenAbsent);
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0})));
    ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 0})));
    const std::array payloads{std::string("{"),
                              std::string("{}"),
                              std::string(R"({"extension":"\"\\)"),
                              std::string(5000, '['),
                              std::string(300u * 1024u, '\n') + "?",
                              std::string("{\"chunks\":[]}"),
                              Persistence::SerializeWorldStreamingStateSnapshotJson(disk)};
    for (const auto& payload : payloads) {
        const std::vector<Save::ContainerRecord> records{
            {Chunk::calculate_id({0, 0, 0}), 0, 1, payload}};
        ASSERT_TRUE(Save::upsert_container_records(Save::region_file_path(root, 0, 0), records));
        const auto refusals = memory->refusals();
        EXPECT_FALSE(producer.admit_saved_source(root, reads, error));
        EXPECT_EQ(memory->used(), admitted);
        if (payload.front() == '\n') {
            EXPECT_GT(memory->refusals(), refusals);
        }
    }
}

TEST(FarWorldAuthorityProducer, ContainerRecordLimitsChunkControlsBeforePublishing) {
    for (const bool multiple : {false, true}) {
        WorldStreamingState disk;
        if (multiple) {
            ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0})));
            ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 0})));
        }
        const auto payload = Persistence::SerializeWorldStreamingStateSnapshotJson(disk);
        WorldStreamingState loaded;
        std::vector<std::string> errors;
        EXPECT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(payload, loaded, errors));
        EXPECT_EQ(loaded.size(), multiple ? 2u : 0u);
        errors.clear();
        const Persistence::ChunkAuthorityLoadPolicy policy{.terrain_edited = true,
                                                           .migrate_legacy_water = false,
                                                           .validate_record_authority = true,
                                                           .allow_unflagged_water = false};
        EXPECT_FALSE(
            Persistence::LoadWorldStreamingStateSnapshotJson(payload, loaded, errors, policy));
        EXPECT_EQ(loaded.size(), 0u);
        EXPECT_FALSE(errors.empty());
    }
}

TEST_F(FarWorldSourceCaptureTest, IndexedSourceWithDerivedOnlyRegionAdmitsCommittedAuthority) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0}, 7.0f)));
    {
        Persistence::SaveTransaction transaction(root, 0, {}, Save::member_digest);
        ASSERT_TRUE(transaction.begin(nullptr));
        ASSERT_TRUE(Save{}.save_world(disk, root));
        ASSERT_TRUE(Save::finalize_indexed_envelope(root, nullptr));
        ASSERT_TRUE(transaction.commit(nullptr));
    }
    World::FarLodTile tile;
    tile.tier = World::FarLodTier::F2;
    tile.rx = 10;
    tile.rz = 10;
    tile.samples_per_side = World::FarLodSamplesPerSide(tile.tier);
    tile.height_q.assign(tile.sample_count(), 0);
    tile.material.assign(tile.sample_count(), 0);
    tile.flags.assign(tile.sample_count(), 0);
    ASSERT_TRUE(World::FarLodStore(root).save_tile(tile));
    ASSERT_TRUE(Save::validate_save(root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    const auto committed = producer.read_committed({}, reads);
    ASSERT_EQ(committed.membership, Save::AuthorityMembership::Present) << committed.error;
    ASSERT_EQ(committed.chunks.size(), 1u);
    EXPECT_GT(committed.generation, 0u);
    EXPECT_EQ(committed.chunks.front()->sdf_data.front(), 7.0f);
    EXPECT_EQ(producer.read_committed({320, 320, 320, 320}, reads).membership,
              Save::AuthorityMembership::ProvenAbsent);
    Request();
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    ASSERT_EQ(producer.capture()->committed.chunks.size(), 1u);
    EXPECT_EQ(producer.capture()->committed.generation, committed.generation);
    EXPECT_EQ(producer.capture()->committed.chunks.front()->sdf_data.front(), 7.0f);
}

TEST_F(FarWorldSourceCaptureTest, IndexedDerivedOnlyRegionScansReleaseScratchPerRegion) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0}, 7.0f)));
    {
        Persistence::SaveTransaction transaction(root, 0, {}, Save::member_digest);
        ASSERT_TRUE(transaction.begin(nullptr));
        ASSERT_TRUE(Save{}.save_world(disk, root));
        ASSERT_TRUE(Save::finalize_indexed_envelope(root, nullptr));
        ASSERT_TRUE(transaction.commit(nullptr));
    }
    const auto save_derived = [this](int rx) {
        World::FarLodTile tile;
        tile.tier = World::FarLodTier::F2;
        tile.rx = rx;
        tile.rz = 10;
        tile.samples_per_side = World::FarLodSamplesPerSide(tile.tier);
        tile.height_q.assign(tile.sample_count(), 0);
        tile.material.assign(tile.sample_count(), 0);
        tile.flags.assign(tile.sample_count(), 0);
        ASSERT_TRUE(World::FarLodStore(root).save_tile(tile));
        const auto path = Save::region_file_path(root, rx, 10);
        std::vector<Save::ContainerRecord> records;
        ASSERT_TRUE(Save::read_container_records(path, records));
        ASSERT_EQ(records.size(), 1u);
        const auto& payload = records.front().payload;
        // One F2 tile without SDF bricks: the encoded container is below 17 KiB.
        ASSERT_EQ(payload.size(), 72u + tile.sample_count() * 4u);
        // Coordinates are part of the payload. A literal-only LZ4 block makes
        // every container the same size regardless of coordinates or compressor.
        std::string compressed(1, std::bit_cast<char>(static_cast<unsigned char>(0xf0)));
        const auto extra_literals = payload.size() - 15u;
        compressed.append(extra_literals / 255u,
                          std::bit_cast<char>(static_cast<unsigned char>(0xff)));
        compressed.push_back(static_cast<char>(extra_literals % 255u));
        compressed.append(payload);
        // Preserve the generated LMR1 control and single record header, changing
        // only its little-endian compressed-size field (the final four bytes).
        std::array<char, 26> header{};
        {
            std::ifstream input(path, std::ios::binary);
            ASSERT_TRUE(input.read(header.data(), static_cast<std::streamsize>(header.size())));
        }
        for (std::size_t byte = 0; byte < 4; ++byte)
            header[22 + byte] = std::bit_cast<char>(
                static_cast<unsigned char>((compressed.size() >> (byte * 8u)) & 0xffu));
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(header.data(), static_cast<std::streamsize>(header.size()));
        output.write(compressed.data(), static_cast<std::streamsize>(compressed.size()));
        output.close();
        ASSERT_TRUE(output);
    };
    const auto admission_peak = [this] {
        const auto memory = std::make_shared<World::FarVolumeMemoryPool>(64u * 1024u * 1024u);
        Save::AuthorityWindowReader reader(memory);
        std::string error;
        EXPECT_EQ(reader.admission_scan_scratch_peak_bytes(), 0u);
        EXPECT_TRUE(reader.admit(root, reads, error)) << error;
        const auto peak = reader.admission_scan_scratch_peak_bytes();
        auto invalid_reads = reads;
        invalid_reads.members = 0;
        EXPECT_FALSE(reader.admit(root, invalid_reads, error));
        EXPECT_EQ(reader.admission_scan_scratch_peak_bytes(), peak);
        return peak;
    };
    const auto base_peak = admission_peak();
    ASSERT_NO_FATAL_FAILURE(save_derived(10));
    ASSERT_TRUE(Save::validate_save(root));
    const auto one_region_peak = admission_peak();
    EXPECT_EQ(base_peak, 0u);
    ASSERT_GT(one_region_peak, 0u);
    for (int rx = 11; rx < 18; ++rx)
        ASSERT_NO_FATAL_FAILURE(save_derived(rx));
    ASSERT_TRUE(Save::validate_save(root));
    const auto eight_region_peak = admission_peak();
    // Count only scan reservations, excluding the inventory's platform-dependent
    // path storage. Retaining even one earlier scan increases this exact peak.
    EXPECT_EQ(eight_region_peak, one_region_peak);
}

TEST_F(FarWorldSourceCaptureTest, AdjacentWaterRevisionsCannotCancelOneAnother) {
    auto first = WaterOwner({0, 0, 0});
    auto second = WaterOwner({1, 0, 0});
    // The old commutative sum swapped the two XOR terms on a simultaneous 0 -> 1.
    const auto legacy = [&] {
        return (first->get_id() ^ first->water_revision()) +
               (second->get_id() ^ second->water_revision());
    };
    const auto token = legacy();
    producer.changes()->membership(first, false, true);
    producer.changes()->membership(second, false, true);
    Request();
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().latest_ready);
    const auto serial = producer.capture_status().serving_serial;
    first->water_depth_mm[0] = 17;
    second->water_depth_mm[0] = 29;
    first->mark_water_state_dirty();
    second->mark_water_state_dirty();
    ASSERT_EQ(legacy(), token);
    ASSERT_TRUE(producer.needs_capture_boundary());
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().latest_ready);
    ASSERT_GT(producer.capture_status().serving_serial, serial);
    const auto& images = producer.capture()->published;
    ASSERT_EQ(images.size(), 2u);
    for (const auto& image : images) {
        ASSERT_FALSE(image.depth.empty());
        EXPECT_EQ(image.depth.front(), image.coords.x == 0 ? 17 : 29);
    }
}

TEST_F(FarWorldSourceCaptureTest, UnchangedCapturePollsVisitNoResidentOrParkedRecords) {
    std::vector<std::shared_ptr<Chunk>> owners;
    for (int x = 0; x < 512; ++x) {
        owners.push_back(WaterOwner({x, 0, 0}));
        producer.changes()->membership(owners.back(), x % 2 != 0, true);
    }
    Request();
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().latest_ready);
    const auto before = producer.counters();
    ASSERT_GT(before.index_visited, 0u);
    const auto serial = producer.capture_status().serving_serial;
    const auto decodes = Save::chunk_record_decode_count_for_testing();
    for (int poll = 0; poll < 32; ++poll) {
        EXPECT_FALSE(producer.needs_capture_boundary());
        EXPECT_EQ(producer.pump_capture(64), 0u);
    }
    const auto after = producer.counters();
    EXPECT_EQ(after.tick_items, before.tick_items);
    EXPECT_EQ(after.index_visited, before.index_visited);
    EXPECT_EQ(after.query_items, before.query_items);
    EXPECT_EQ(after.copied_records, before.copied_records);
    EXPECT_EQ(Save::chunk_record_decode_count_for_testing(), decodes);
    EXPECT_EQ(producer.capture_status().serving_serial, serial);
    owners[1]->mark_water_state_dirty();
    EXPECT_TRUE(producer.needs_capture_boundary());
}

TEST_F(FarWorldSourceCaptureTest, CopiesAllWindowsAtOneBoundaryAndCoalescesSuccessorEdits) {
    auto first = Edited({0, 0, 0}, 1.0f);
    auto second = Edited({1, 0, 0}, 2.0f);
    first->set_water_authority();
    first->current_water_resolution.store(4);
    first->water_bed_mm.assign(16, 0);
    first->water_depth_mm.assign(16, 3);
    producer.changes()->membership(first, false, true);
    producer.changes()->membership(second, true, true);
    Request();
    producer.pump_capture();
    EXPECT_EQ(producer.counters().copied_records, 2u);
    EXPECT_FALSE(producer.configure_capture({reads, 3, SourceCaptureClock()}));
    first->sdf_data[0] = 3.0f;
    second->sdf_data[0] = 4.0f;
    first->water_depth_mm[0] = 8;
    first->mark_water_state_dirty();
    first->mark_voxel_data_dirty();
    second->mark_voxel_data_dirty();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    ASSERT_EQ(producer.capture()->published.size(), 2u);
    EXPECT_EQ(producer.capture()->published[0].sdf[0], 1.0f);
    EXPECT_EQ(producer.capture()->published[1].sdf[0], 2.0f);
    EXPECT_EQ(producer.capture()->published[0].depth[0], 3);
    EXPECT_TRUE(producer.capture_status().queued);
    EXPECT_FALSE(producer.capture_status().latest_ready);
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    EXPECT_EQ(producer.capture()->published[0].sdf[0], 3.0f);
    EXPECT_EQ(producer.capture()->published[1].sdf[0], 4.0f);
    EXPECT_EQ(producer.capture()->published[0].depth[0], 8);
    EXPECT_TRUE(producer.capture_status().latest_ready);
    EXPECT_EQ(producer.counters().copied_records, 4u);
    const auto before = producer.counters();
    producer.pump_capture();
    EXPECT_EQ(producer.counters().copied_records, before.copied_records);
    EXPECT_EQ(producer.counters().query_items, before.query_items);
}

TEST_F(FarWorldSourceCaptureTest, WantedReplacementRetainsActiveWindowAndOnlyLatestSuccessor) {
    for (int x = 0; x < 3; ++x) {
        producer.changes()->membership(Edited({x, 0, 0}, static_cast<float>(x)), false, true);
    }
    const std::array<Save::AuthorityWindow, 1> first{{{0, 0, 0, 0}}};
    const std::array<Save::AuthorityWindow, 1> second{{{1, 1, 0, 0}}};
    const std::array<Save::AuthorityWindow, 1> latest{{{2, 2, 0, 0}}};
    ASSERT_TRUE(producer.request_capture(first));
    producer.pump_capture();
    ASSERT_TRUE(producer.request_capture(second));
    ASSERT_TRUE(producer.request_capture(latest));
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    EXPECT_EQ(producer.capture()->window.min_chunk_x, 0);
    EXPECT_EQ(producer.capture()->published[0].sdf[0], 0.0f);
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    EXPECT_EQ(producer.capture()->window.min_chunk_x, 2);
    EXPECT_EQ(producer.capture()->published[0].sdf[0], 2.0f);
    EXPECT_EQ(producer.counters().copied_records, 2u);
    EXPECT_TRUE(producer.capture_status().latest_ready);
}

TEST_F(FarWorldSourceCaptureTest, ContinuousEditsFinishActiveCaptureEveryTwoPumps) {
    auto chunk = Edited({0, 0, 0});
    producer.changes()->membership(chunk, false, true);
    Request();
    for (unsigned frame = 0; frame < 12; ++frame) {
        chunk->sdf_data[0] = static_cast<float>(frame);
        chunk->mark_voxel_data_dirty();
        producer.pump_capture();
        if (frame % 2u == 1u) {
            ASSERT_NE(producer.capture(), nullptr);
            EXPECT_EQ(producer.capture()->serial, frame / 2u + 1u);
            EXPECT_EQ(producer.capture()->published[0].sdf[0], static_cast<float>(frame - 1u));
        }
    }
    EXPECT_LE(producer.counters().copied_records, 6u);
}

TEST_F(FarWorldSourceCaptureTest, DeadlineRefusesAndPreservesServingCapture) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* serving = producer.capture();
    ASSERT_NE(serving, nullptr);
    ASSERT_TRUE(producer.configure_capture({reads, 1, SourceCaptureClock()}));
    Request();
    producer.pump_capture();
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::DeadlineExceeded);
    EXPECT_EQ(producer.capture(), serving);
    EXPECT_FALSE(producer.capture_status().latest_ready);
    EXPECT_FALSE(producer.capture_status().active);
}

TEST_F(FarWorldSourceCaptureTest, ReaderFenceRetainsStateAndDeadlineIncludesPausedFrames) {
    Request();
    producer.fence_source_reads(true);
    std::string error;
    EXPECT_FALSE(producer.admit_saved_source(root, reads, error));
    EXPECT_FALSE(producer.refresh_saved_source(root, error));
    EXPECT_EQ(producer.read_committed({}, reads).membership,
              Save::AuthorityMembership::Unavailable);
    producer.pump_capture();
    EXPECT_FALSE(producer.capture_status().active);
    producer.fence_source_reads(false);
    producer.pump_capture();
    producer.fence_source_reads(true);
    producer.pump_capture();
    EXPECT_EQ(producer.capture(), nullptr);
    producer.fence_source_reads(false);
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    Request();
    producer.pump_capture();
    producer.fence_source_reads(true);
    for (unsigned frame = 0; frame < 3; ++frame) {
        producer.pump_capture();
    }
    EXPECT_EQ(producer.capture_status().error, Producer::Error::DeadlineExceeded);
    EXPECT_FALSE(producer.capture_status().latest_ready);
}

TEST_F(FarWorldSourceCaptureTest, SourceReplacementCannotMixCapturedVolatileAndCommittedData) {
    auto chunk = Edited({0, 0, 0}, 5.0f);
    producer.changes()->membership(chunk, false, true);
    Request();
    producer.pump_capture();
    producer.invalidate_source();
    EXPECT_EQ(producer.read_committed({}, reads).membership,
              Save::AuthorityMembership::Unavailable);
    WorldStreamingState replacement;
    ASSERT_TRUE(replacement.insert_chunk(Edited({1, 0, 0}, 7.0f)));
    ASSERT_TRUE(Save{}.save_world(replacement, root));
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error));
    chunk->sdf_data[0] = 9.0f;
    producer.pump_capture();
    EXPECT_EQ(producer.capture(), nullptr);
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    EXPECT_EQ(producer.capture()->published[0].sdf[0], 9.0f);
    ASSERT_EQ(producer.capture()->committed.chunks.size(), 1u);
    EXPECT_EQ(producer.capture()->committed.chunks[0]->sdf_data[0], 7.0f);
    EXPECT_EQ(producer.capture()->committed.generation, 0u);
}

TEST_F(FarWorldSourceCaptureTest, ChangedCommittedGenerationRefusesUntilFreshBoundary) {
    WorldStreamingState disk;
    auto chunk = Edited({0, 0, 0}, 1.0f);
    ASSERT_TRUE(disk.insert_chunk(chunk));
    const auto commit = [&]() {
        Persistence::SaveTransaction transaction(root, 0, {}, Save::member_digest);
        ASSERT_TRUE(transaction.begin(nullptr));
        ASSERT_TRUE(Save{}.save_world(disk, root));
        ASSERT_TRUE(Save::finalize_indexed_envelope(root, nullptr));
        ASSERT_TRUE(transaction.commit(nullptr));
    };
    ASSERT_NO_FATAL_FAILURE(commit());
    std::string error;
    ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
    Request();
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    const auto generation = producer.capture()->committed.generation;
    EXPECT_GT(generation, 0u);
    const auto* accepted = producer.capture();
    Request();
    producer.pump_capture();
    chunk->sdf_data[0] = 3.0f;
    chunk->mark_voxel_data_dirty();
    ASSERT_NO_FATAL_FAILURE(commit());
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
    EXPECT_FALSE(producer.capture_read_error().empty());
    EXPECT_EQ(producer.capture(), accepted);
    EXPECT_EQ(producer.capture()->committed.generation, generation);
    ASSERT_TRUE(producer.refresh_saved_source(root, error)) << error;
    EXPECT_EQ(producer.capture_boundary_reason(), Producer::CaptureReason::SavedSource);
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    EXPECT_GT(producer.capture()->committed.generation, generation);
    EXPECT_EQ(producer.capture()->committed.chunks[0]->sdf_data[0], 3.0f);
}

TEST_F(FarWorldSourceCaptureTest, InvalidRequestsAndMissingSourcesNeverReplaceAcceptedCapture) {
    Request();
    producer.pump_capture();
    producer.pump_capture();
    const auto* serving = producer.capture();
    ASSERT_NE(serving, nullptr);
    EXPECT_FALSE(producer.request_capture({}));
    Producer cold(Limits());
    const std::array<Save::AuthorityWindow, 1> single{{{0, 0, 0, 0}}};
    EXPECT_FALSE(cold.request_capture(single));
    ASSERT_TRUE(cold.configure_capture({reads, 3, SourceCaptureClock()}));
    EXPECT_FALSE(cold.request_capture(single));
    // Disjoint windows are read separately, so only a single window that alone
    // exceeds the per-read column bound is an invalid request.
    const std::array<Save::AuthorityWindow, 1> wide{{{0, 100, 0, 0}}};
    EXPECT_FALSE(producer.request_capture(wide));
    auto invalid = reads;
    invalid.decoded_total_bytes = 0;
    EXPECT_FALSE(producer.configure_capture({invalid, 3, SourceCaptureClock()}));
    EXPECT_FALSE(producer.configure_capture({reads, 0, SourceCaptureClock()}));
    EXPECT_FALSE(producer.configure_capture({reads, 3}));
    EXPECT_EQ(producer.capture(), serving);
    Request();
    producer.pump_capture();
    std::filesystem::remove_all(root);
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
    EXPECT_FALSE(producer.capture_read_error().empty());
    EXPECT_EQ(producer.capture(), serving);
    EXPECT_FALSE(producer.capture_status().latest_ready);
}

TEST_F(FarWorldSourceCaptureTest, MalformedVolatileCaptureRefusesBeforeReadingAndCanRetry) {
    auto chunk = Edited({0, 0, 0});
    producer.changes()->membership(chunk, false, true);
    chunk->sdf_data.clear();
    Request();
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::AuthorityUnavailable);
    EXPECT_EQ(producer.capture(), nullptr);
    EXPECT_FALSE(producer.capture_status().active);
    chunk->sdf_data = Edited({0, 0, 0})->sdf_data;
    chunk->mark_voxel_data_dirty();
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
}

void ExpectRetiredCoverageRefusal(Producer& producer,
                                  const std::shared_ptr<Systems::SHIELD_WorldSystem>& world,
                                  const World::FarVolumeRequest& request,
                                  const Producer::FrozenPolicy& policy,
                                  const World::FarFrozenCaptureLimits& limits) {
    EXPECT_EQ(producer.start_coverage(world, {request.key, {}}, policy, limits).source,
              Producer::Error::AuthorityUnavailable);
    auto coverage = request;
    const auto refused = producer.pump_coverage(1, coverage);
    EXPECT_EQ(refused.result.source, Producer::Error::AuthorityUnavailable);
    EXPECT_EQ(refused.work, 0u);
    EXPECT_EQ(coverage, request);
}

TEST(FarWorldAuthorityProducer, RetiredBindingRefusesBeforeSampling) {
    const auto root = TestSupport::CreateUniqueTempDirectory("retired_capture_");
    struct Cleanup {
        const std::filesystem::path& path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{root};
    ASSERT_TRUE(Save{}.save_world(WorldStreamingState{}, root));
    const Save::AuthorityReadLimits reads{
        64, 512, 1024, 8192, 4194304, 16777216, 4194304, 16777216, 131072};
    const Producer::CaptureLimits capture_limits{reads, 4, SourceCaptureClock()};
    const std::array<Save::AuthorityWindow, 1> windows{{{-34, 34, -34, 34}}};
    const Producer::FrozenPolicy policy{
        1, World::FarCaveMode::BandLimited, World::FarVolumeNumericProfile::RawFloat, 4};
    const World::FarVolumeRequest request{{1, 0, 0}, {-16, 16}, 1};
    const auto pool = SourceMemory();
    // Retire during committed-source assembly, while ready, and during sampling.
    for (const unsigned phase : {0u, 1u, 2u}) {
        SCOPED_TRACE(phase);
        Producer producer({512, 4u * 1024u * 1024u, 8192, SourceMemory()});
        std::string error;
        ASSERT_TRUE(producer.configure_capture(capture_limits));
        ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
        ASSERT_TRUE(producer.request_capture(windows));
        producer.pump_capture();
        ASSERT_TRUE(producer.capture_status().active);
        if (phase != 0) {
            producer.pump_capture();
            ASSERT_TRUE(producer.capture_status().latest_ready);
        }
        auto world = std::make_shared<Systems::SHIELD_WorldSystem>(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
        const std::weak_ptr<const Systems::SHIELD_WorldSystem> lifetime = world;
        World::FarFrozenCaptureWork work({100'000, 2'000'000, 200'000});
        World::FarFrozenCaptureLimits limits{1, 100'000, 2'000'000, 200'000, 32u * 1024u * 1024u};
        limits.work = &work;
        if (phase == 2) {
            ASSERT_TRUE(producer.start_frozen(world, request, policy, limits, pool).ok());
            EXPECT_TRUE(producer.frozen_active());
        }
        producer.retire();
        EXPECT_TRUE(producer.retired());
        EXPECT_FALSE(producer.frozen_active());
        EXPECT_EQ(producer.capture(), nullptr);
        const auto attempts = pool->attempts();
        std::shared_ptr<const World::FarFrozenObservation> output;
        for (const std::uint64_t budget : {0u, 1u}) {
            const auto refused = producer.pump_frozen(budget, output);
            EXPECT_EQ(refused.result.source, Producer::Error::AuthorityUnavailable);
            EXPECT_EQ(refused.work, 0u);
            EXPECT_FALSE(output);
        }
        EXPECT_EQ(producer.start_frozen(world, request, policy, limits, pool).source,
                  Producer::Error::AuthorityUnavailable);
        ExpectRetiredCoverageRefusal(producer, world, request, policy, limits);
        EXPECT_EQ(producer.compose_frozen(*world, request, policy, limits, pool, output).source,
                  Producer::Error::AuthorityUnavailable);
        EXPECT_EQ(work.counts().height, 0u);
        EXPECT_EQ(work.counts().density, 0u);
        EXPECT_EQ(work.counts().water, 0u);
        EXPECT_EQ(pool->attempts(), attempts);
        producer.fence_source_reads(false);
        producer.invalidate_source();
        EXPECT_FALSE(producer.configure_capture(capture_limits));
        EXPECT_FALSE(producer.admit_saved_source(root, reads, error));
        EXPECT_FALSE(producer.refresh_saved_source(root, error));
        EXPECT_FALSE(producer.request_capture(windows));
        EXPECT_FALSE(producer.set_wanted(windows));
        EXPECT_EQ(producer.read_committed(windows[0], reads).membership,
                  Save::AuthorityMembership::Unavailable);
        Producer::Images images;
        EXPECT_EQ(producer.copy_published(windows[0], images),
                  Producer::Error::AuthorityUnavailable);
        EXPECT_TRUE(images.empty());
        EXPECT_EQ(producer.tick().visited, 0u);
        producer.pump_capture();
        EXPECT_EQ(producer.capture_status().error, Producer::Error::AuthorityUnavailable);
        EXPECT_FALSE(producer.capture_status().active);
        EXPECT_FALSE(producer.capture_status().queued);
        EXPECT_TRUE(producer.capture_status().paused);
        EXPECT_FALSE(producer.capture_status().latest_ready);
        producer.retire();
        world.reset();
        EXPECT_TRUE(lifetime.expired());
        EXPECT_EQ(pool->used(), 0u);
    }
}

class FarWorldFrozenComposeTest : public testing::Test {
protected:
    std::filesystem::path root = TestSupport::CreateUniqueTempDirectory("frozen_compose_");
    std::shared_ptr<World::FarVolumeMemoryPool> source_memory = SourceMemory();
    Producer producer{{512, 4u * 1024u * 1024u, 8192, source_memory}};
    Save::AuthorityReadLimits reads{
        64, 512, 1024, 8192, 4194304, 16777216, 4194304, 16777216, 131072};
    World::FarFrozenCaptureLimits limits{1, 100'000, 2'000'000, 200'000, 32u * 1024u * 1024u};
    std::shared_ptr<World::FarVolumeMemoryPool> pool =
        std::make_shared<World::FarVolumeMemoryPool>(64u * 1024u * 1024u);
    std::shared_ptr<Systems::SHIELD_WorldSystem> world;
    Producer::FrozenPolicy policy;
    void SetUp() override {
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.caves_enabled = false;
        params.base_amplitude = params.peaks_amplitude = 0;
        params.continental_spline = {{-1, 0}, {1, 0}};
        world = std::make_shared<Systems::SHIELD_WorldSystem>(nullptr, nullptr, params, 1337);
        policy = {World::WorldFarVolumeIdentity(*world,
                                                World::FarCaveMode::BandLimited,
                                                World::FarVolumeNumericProfile::RawFloat,
                                                4),
                  World::FarCaveMode::BandLimited,
                  World::FarVolumeNumericProfile::RawFloat,
                  4};
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
    void Capture(const WorldStreamingState& disk) {
        ASSERT_TRUE(Save{}.save_world(disk, root));
        std::string error;
        ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
        ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
        const std::array<Save::AuthorityWindow, 1> windows{{{-34, 66, -34, 34}}};
        ASSERT_TRUE(producer.request_capture(windows));
        producer.pump_capture();
        producer.pump_capture();
        ASSERT_NE(producer.capture(), nullptr);
    }
    World::FarVolumeRequest Request(std::int64_t x = 0) const {
        return {{1, x, 0}, {-16, 16}, policy.pristine_identity};
    }
    Producer::FrozenResult Compose(std::shared_ptr<const World::FarFrozenObservation>& output,
                                   std::int64_t x = 0) {
        return producer.compose_frozen(*world, Request(x), policy, limits, pool, output);
    }

    void PumpPreparedTile(Producer& session,
                          const World::FarVolumeRequest& request,
                          bool limited,
                          World::FarFrozenFrameWork& spent,
                          std::vector<std::uint64_t>& identities);
    void RunPreparedTiles(const Systems::TerrainGenParams& params,
                          unsigned workers,
                          bool limited,
                          World::FarFrozenFrameWork& spent,
                          std::vector<std::uint64_t>& identities);
};

TEST_F(FarWorldFrozenComposeTest,
       GeneratedRiverFallbackAndSeededVolumeMatchTheirSamplingFootprints) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.height_offset = 200.0f;
    params.base_amplitude = params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    world->set_params(params);
    for (const int resolution : {4, 8, 16, 32}) {
        policy.water_resolution = resolution;
        policy.pristine_identity =
            World::WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, resolution);
        ASSERT_NO_FATAL_FAILURE(Capture(WorldStreamingState{}));
        std::shared_ptr<const World::FarFrozenObservation> image;
        ASSERT_TRUE(Compose(image).ok());
        ASSERT_NE(image, nullptr);
        const auto sample = image->WaterSample(0, 0, 0);
        if (!sample) {
            FAIL() << "Generated river water sample is absent";
            return;
        }
        const float center = 8.0f / static_cast<float>(resolution);
        const float bed = world->GetTerrainHeightAt(center, center);
        const float generated = params.river_depth * world->RiverInfluenceAt(center, center);
        ASSERT_GT(bed, SEA_LEVEL);
        ASSERT_GT(generated, 0.02f);
        EXPECT_TRUE(sample->wet);
        EXPECT_NEAR(sample->surface_height - bed, generated, 0.001f);
        const auto bed_mm = static_cast<std::int32_t>(std::round(bed * 1000.0f));
        const auto depth_mm = static_cast<std::int32_t>(
            std::round(static_cast<double>(world->WaterLevelAt(center, center) - bed) * 1000.0));
        const float surface = static_cast<float>(std::int64_t(bed_mm) + depth_mm) / 1000.0f;
        EXPECT_EQ(std::bit_cast<std::uint32_t>(sample->surface_height),
                  std::bit_cast<std::uint32_t>(surface));
        if (resolution <= 16) {
            Systems::WaterSystem water(nullptr, world.get());
            water.SetSimResolution(resolution);
            Chunk seeded({0, 0, 0});
            water.InitializeGeneratedWater(seeded);
            EXPECT_EQ(seeded.water_bed_mm[0], bed_mm);
            // The unowned render fallback is a point surface. Simulation seeds
            // area-integrated depth, so coarse cells need a volume oracle.
            water.SetSimResolution(16);
            Chunk canonical({0, 0, 0});
            water.InitializeGeneratedWater(canonical);
            std::vector<std::int32_t> expected(seeded.water_depth_mm.size());
            ASSERT_TRUE(ResampleWaterDepths(canonical.water_depth_mm, 16, expected, resolution));
            EXPECT_EQ(seeded.water_depth_mm, expected);
            if (resolution == 16) {
                EXPECT_EQ(seeded.water_depth_mm[0], depth_mm);
            }
        }
    }
}

TEST_F(FarWorldFrozenComposeTest, ColdRowsPreserveScalarTileFingerprintsAcrossPumpBoundaries) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = true;
    params.surface_breaks_enabled = true;
    world->set_params(params);
    Producer session({512, 4u * 1024u * 1024u, 300'000, source_memory});
    reads.members = 512;
    ASSERT_TRUE(Save{}.save_world(WorldStreamingState{}, root));
    std::string error;
    ASSERT_TRUE(session.admit_saved_source(root, reads, error)) << error;
    ASSERT_TRUE(session.configure_capture({reads, 4, SourceCaptureClock()}));
    for (const auto mode : {World::FarCaveMode::BandLimited, World::FarCaveMode::BoxFiltered}) {
        policy.caves = mode;
        policy.pristine_identity = World::WorldFarVolumeIdentity(*world, mode, policy.numeric, 4);
        for (const auto tier : {1u, 2u, 3u, 4u, 5u}) {
            SCOPED_TRACE(::testing::Message() << "tier " << tier << " mode " << int(mode));
            const auto brick = std::int64_t(World::kFarTierTable[tier - 1].brick_edge_meters);
            const World::FarVolumeRequest request{
                {tier, -1, 0}, {-brick, brick}, policy.pristine_identity};
            Save::AuthorityWindow window;
            ASSERT_TRUE(Producer::source_window(request.key, window));
            ASSERT_TRUE(session.request_capture({&window, 1}));
            session.pump_capture();
            session.pump_capture();
            ASSERT_TRUE(session.capture_status().latest_ready);

            // Synchronous composition uses the original point sampler and all three
            // terrain resolvers. The fingerprint folds every height, both complete
            // density/material arrays, water and halo samples in canonical order.
            std::shared_ptr<const World::FarFrozenObservation> scalar, retained;
            ASSERT_TRUE(session.compose_frozen(*world, request, policy, limits, pool, scalar).ok());
            auto columns = session.retain_coverage_columns(world);
            ASSERT_TRUE(columns);
            ASSERT_TRUE(session.start_coverage(world, {request.key, {}}, policy, limits).ok());
            World::FarVolumeRequest discovered;
            while (session.frozen_active())
                ASSERT_TRUE(session.pump_coverage(257, discovered).result.ok());
            EXPECT_EQ(discovered.key, request.key);
            constexpr std::uint64_t nodes = 131 * 131 * 11;
            World::FarFrozenCaptureWork work({100'000, nodes, 200'000});
            auto bounded = limits;
            bounded.work = &work;
            ASSERT_TRUE(session.start_frozen(world, request, policy, bounded, pool).ok());
            while (session.frozen_active()) {
                const auto before = work.counts().density;
                const auto step = session.pump_frozen(257, retained);
                ASSERT_TRUE(step.result.ok()) << int(step.result.capture);
                ASSERT_GT(step.work, 0u);
                ASSERT_LE(step.work, 257u);
                ASSERT_LE(work.counts().density - before, step.work);
            }
            ASSERT_TRUE(retained);
            EXPECT_EQ(work.counts().density, nodes);
            EXPECT_EQ(work.counts().height, 131u * 131u);
            EXPECT_EQ(work.counts().water, 131u * 131u);
            EXPECT_EQ(retained->content_identity(), scalar->content_identity());
            EXPECT_EQ(retained->payload_bytes(), scalar->payload_bytes());
        }
    }
}

void FarWorldFrozenComposeTest::PumpPreparedTile(Producer& session,
                                                 const World::FarVolumeRequest& request,
                                                 bool limited,
                                                 World::FarFrozenFrameWork& spent,
                                                 std::vector<std::uint64_t>& identities) {
    World::FarFrozenCaptureWork work({100'000, 2'000'000, 200'000});
    auto bounded = limits;
    bounded.work = &work;
    World::FarFrozenFrameWork frame;
    bounded.frame_work = limited ? &frame : nullptr;
    ASSERT_TRUE(session.start_frozen(world, request, policy, bounded, pool).ok());
    std::uint64_t pumps = 0;
    std::shared_ptr<const World::FarFrozenObservation> image;
    while (session.frozen_active()) {
        // Neither is a multiple of the 64 samples of a batch.
        frame = {100, 700};
        const auto step = session.pump_frozen(limited ? 100'000 : 257, image);
        ASSERT_TRUE(step.result.ok()) << int(step.result.capture);
        ASSERT_LE(step.records, step.work);
        if (limited) {
            ASSERT_GT(step.work, 0u);
            ASSERT_LE(step.work - step.records, 100u);
            ASSERT_LE(step.records, 700u);
        }
        spent.full += step.work - step.records;
        spent.records += step.records;
        ++pumps;
    }
    ASSERT_TRUE(image);
    EXPECT_EQ(work.counts().density, 131u * 131u * 11u);
    identities.push_back(image->content_identity());
    // Nor does a tile take another frame because workers help with it.
    if (!limited)
        identities.push_back(pumps);
}

void FarWorldFrozenComposeTest::RunPreparedTiles(const Systems::TerrainGenParams& params,
                                                 unsigned workers,
                                                 bool limited,
                                                 World::FarFrozenFrameWork& spent,
                                                 std::vector<std::uint64_t>& identities) {
    SCOPED_TRACE(workers);
    spent = {0, 0};
    JobSystem jobs;
    if (workers)
        jobs.startup(workers);
    world = std::make_shared<Systems::SHIELD_WorldSystem>(
        workers ? &jobs : nullptr, nullptr, params, 1337);
    policy.pristine_identity =
        World::WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, 4);
    const auto memory = std::make_shared<World::FarVolumeMemoryPool>(std::uint64_t{128} << 20);
    Producer session({512, 4u * 1024u * 1024u, 300'000, memory});
    std::string error;
    ASSERT_TRUE(session.admit_saved_source(root, reads, error)) << error;
    ASSERT_TRUE(session.configure_capture({reads, 4, SourceCaptureClock()}));
    const auto brick = std::int64_t(World::kFarTierTable[1].brick_edge_meters);
    std::vector<World::FarVolumeRequest> requests;
    std::vector<Save::AuthorityWindow> windows;
    for (const std::int64_t x : {-1, 0, 1, 2, 3, 4}) {
        requests.push_back({{2, x, 0}, {-brick, brick}, policy.pristine_identity});
        ASSERT_TRUE(Producer::source_window(requests.back().key, windows.emplace_back()));
    }
    ASSERT_TRUE(session.request_capture(windows));
    for (int i = 0; i < 16 && !session.capture_status().latest_ready; ++i)
        session.pump_capture();
    ASSERT_TRUE(session.capture_status().latest_ready);
    const auto columns = session.retain_coverage_columns(world);
    ASSERT_TRUE(columns);
    for (const auto& request : requests) {
        ASSERT_TRUE(session.start_coverage(world, {request.key, {}}, policy, limits).ok());
        World::FarVolumeRequest discovered;
        while (session.frozen_active())
            ASSERT_TRUE(session.pump_coverage(4096, discovered).result.ok());
    }
    for (std::size_t i = 0; i < requests.size(); ++i) {
        session.prepare_frozen(world, std::span(requests).subspan(i), policy, limits);
        // At most kBlocks tiles, however many follow.
        EXPECT_LE(memory->used(), std::uint64_t{64} << 20);
        if (workers && i == 0) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (world->far_density_jobs().slabs_sampled() == 0 &&
                   std::chrono::steady_clock::now() < end)
                std::this_thread::yield();
        }
        ASSERT_NO_FATAL_FAILURE(PumpPreparedTile(session, requests[i], limited, spent, identities));
    }
    EXPECT_EQ(world->far_density_jobs().slabs_sampled() > 0, workers > 0);
    // Let go of the world while its job system still runs.
    world.reset();
}

TEST_F(FarWorldFrozenComposeTest, PreparedTilesKeepTheirFingerprintsAndCounts) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = true;
    params.surface_breaks_enabled = true;
    policy.pristine_identity = 0;
    // Work done by the captures of one run, copied and hashed records apart.
    World::FarFrozenFrameWork spent;
    ASSERT_TRUE(Save{}.save_world(WorldStreamingState{}, root));
    reads.members = 512;
    std::vector<std::uint64_t> alone;
    ASSERT_NO_FATAL_FAILURE(RunPreparedTiles(params, 0, false, spent, alone));
    ASSERT_EQ(alone.size(), 12u);
    for (const unsigned workers : {1u, 2u, 4u, 8u}) {
        std::vector<std::uint64_t> aided;
        ASSERT_NO_FATAL_FAILURE(RunPreparedTiles(params, workers, false, spent, aided));
        EXPECT_EQ(aided, alone) << workers;
    }
    // The limits of one frame hold for whoever samples, and a copied sample counts
    // as a record instead of as sampling.
    std::vector<std::uint64_t> slow;
    ASSERT_NO_FATAL_FAILURE(RunPreparedTiles(params, 0, true, spent, slow));
    ASSERT_EQ(slow.size(), 6u);
    for (std::size_t i = 0; i < slow.size(); ++i)
        EXPECT_EQ(slow[i], alone[2 * i]);
    const auto sampled = spent;
    for (const unsigned workers : {1u, 4u}) {
        std::vector<std::uint64_t> aided;
        ASSERT_NO_FATAL_FAILURE(RunPreparedTiles(params, workers, true, spent, aided));
        EXPECT_EQ(aided, slow) << workers;
        EXPECT_GT(spent.records, sampled.records) << workers;
        EXPECT_EQ(spent.full + spent.records, sampled.full + sampled.records) << workers;
    }
}

TEST_F(FarWorldFrozenComposeTest, SeparateFrameWorkAllowancesKeepFullBatchesAndRespectBudget) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = true;
    params.surface_breaks_enabled = true;
    ASSERT_TRUE(Save{}.save_world(WorldStreamingState{}, root));
    reads.members = 512;

    JobSystem jobs;
    jobs.startup(1);
    world = std::make_shared<Systems::SHIELD_WorldSystem>(&jobs, nullptr, params, 1337);
    policy.pristine_identity =
        World::WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, 4);
    const auto memory = std::make_shared<World::FarVolumeMemoryPool>(std::uint64_t{128} << 20);
    Producer session({512, 4u * 1024u * 1024u, 300'000, memory});
    std::string error;
    ASSERT_TRUE(session.admit_saved_source(root, reads, error)) << error;
    ASSERT_TRUE(session.configure_capture({reads, 4, SourceCaptureClock()}));
    const auto brick = std::int64_t(World::kFarTierTable[1].brick_edge_meters);
    const World::FarVolumeRequest request{{2, 0, 0}, {-brick, brick}, policy.pristine_identity};
    Save::AuthorityWindow window{};
    ASSERT_TRUE(Producer::source_window(request.key, window));
    ASSERT_TRUE(session.request_capture(std::span{&window, 1}));
    for (int i = 0; i < 16 && !session.capture_status().latest_ready; ++i)
        session.pump_capture();
    ASSERT_TRUE(session.capture_status().latest_ready);

    std::shared_ptr<const World::FarFrozenObservation> expected;
    ASSERT_TRUE(session.compose_frozen(*world, request, policy, limits, pool, expected).ok());
    ASSERT_TRUE(expected);

    struct ProbeClock {
        mutable std::uint64_t probes = 0;
        static std::uint64_t Now(const void* ctx) noexcept {
            ++static_cast<const ProbeClock*>(ctx)->probes;
            return 0;
        }
    } clock;
    const auto total_columns = 131u * 131u;
    const auto total_density = total_columns * 11u;

    // 1. Self-sampled Density with low records (1) keeps 32-wide batches, Hash with low full (1)
    // keeps 64-wide batches, and total per-pump budget still caps both phases.
    {
        World::FarFrozenCaptureWork work({100'000, 2'000'000, 200'000});
        World::FarFrozenFrameWork frame;
        auto bounded = limits;
        bounded.work = &work;
        bounded.deadline = {ProbeClock::Now, &clock, 1};
        bounded.frame_work = &frame;
        ASSERT_TRUE(session.start_frozen(world, request, policy, bounded, pool).ok());
        std::shared_ptr<const World::FarFrozenObservation> image;
        while (work.counts().height == 0) {
            frame = {};
            ASSERT_TRUE(session.pump_frozen(1, image).result.ok());
        }
        frame = {};
        ASSERT_TRUE(session.pump_frozen(total_columns - 1, image).result.ok());
        // Without retained coverage columns, Column() and BaseWater() each charge one height.
        ASSERT_EQ(work.counts().height, 2 * total_columns);
        ASSERT_EQ(work.counts().density, 0u);

        clock.probes = 0;
        frame = {320, 1};
        const auto dense = session.pump_frozen(100'000, image);
        ASSERT_TRUE(dense.result.ok()) << int(dense.result.capture);
        EXPECT_EQ(dense.work, 320u);
        EXPECT_EQ(dense.records, 0u);
        EXPECT_EQ(frame.full, 0u);
        EXPECT_EQ(frame.records, 1u);
        // 32-wide SIMD batches take ~53 probes; coupled 1-wide took ~961.
        EXPECT_LT(clock.probes, 150u);

        frame = {1000, 1000};
        const auto capped_dense = session.pump_frozen(17, image);
        ASSERT_TRUE(capped_dense.result.ok());
        EXPECT_EQ(capped_dense.work, 17u);
        EXPECT_EQ(capped_dense.records, 0u);

        while (work.counts().density < total_density) {
            frame = {};
            ASSERT_TRUE(
                session.pump_frozen(total_density - work.counts().density, image).result.ok());
        }
        ASSERT_EQ(work.counts().density, total_density);

        clock.probes = 0;
        frame = {1, 640};
        const auto hashed = session.pump_frozen(100'000, image);
        ASSERT_TRUE(hashed.result.ok()) << int(hashed.result.capture);
        EXPECT_EQ(hashed.work, 640u);
        EXPECT_EQ(hashed.records, 640u);
        EXPECT_EQ(frame.full, 1u);
        EXPECT_EQ(frame.records, 0u);
        // 64-record hash batches take ~21 probes; coupled 1-wide took ~641.
        EXPECT_LT(clock.probes, 100u);

        frame = {1000, 1000};
        const auto capped_hash = session.pump_frozen(17, image);
        ASSERT_TRUE(capped_hash.result.ok());
        EXPECT_EQ(capped_hash.work, 17u);
        EXPECT_EQ(capped_hash.records, 17u);

        while (session.frozen_active()) {
            frame = {};
            ASSERT_TRUE(session.pump_frozen(100'000, image).result.ok());
        }
        ASSERT_TRUE(image);
        EXPECT_EQ(image->content_identity(), expected->content_identity());
    }

    // 2. Worker-copied Density with low full (1) keeps 32-wide copy batches.
    {
        const auto columns = session.retain_coverage_columns(world);
        ASSERT_TRUE(columns);
        ASSERT_TRUE(session.start_coverage(world, {request.key, {}}, policy, limits).ok());
        World::FarVolumeRequest discovered;
        while (session.frozen_active())
            ASSERT_TRUE(session.pump_coverage(4096, discovered).result.ok());
        session.prepare_frozen(world, std::span{&request, 1}, policy, limits);
        // Drain the single worker deterministically so slab 0 is complete before Density().
        jobs.shutdown();
        jobs.startup(1);
        ASSERT_GT(world->far_density_jobs().slabs_sampled(), 0u);

        World::FarFrozenCaptureWork work({100'000, 2'000'000, 200'000});
        World::FarFrozenFrameWork frame;
        auto bounded = limits;
        bounded.work = &work;
        bounded.deadline = {ProbeClock::Now, &clock, 1};
        bounded.frame_work = &frame;
        ASSERT_TRUE(session.start_frozen(world, request, policy, bounded, pool).ok());
        std::shared_ptr<const World::FarFrozenObservation> image;
        while (work.counts().height == 0) {
            frame = {};
            ASSERT_TRUE(session.pump_frozen(1, image).result.ok());
        }
        frame = {};
        ASSERT_TRUE(session.pump_frozen(total_columns - 1, image).result.ok());
        ASSERT_EQ(work.counts().height, total_columns);
        ASSERT_EQ(work.counts().density, 0u);

        clock.probes = 0;
        frame = {1, 320};
        const auto copied = session.pump_frozen(100'000, image);
        ASSERT_TRUE(copied.result.ok()) << int(copied.result.capture);
        EXPECT_EQ(copied.work, 320u);
        EXPECT_EQ(copied.records, 320u);
        EXPECT_EQ(frame.full, 1u);
        EXPECT_EQ(frame.records, 0u);
        // 32-wide copy batches take ~53 probes; coupled 1-wide took ~961.
        EXPECT_LT(clock.probes, 150u);

        while (session.frozen_active()) {
            frame = {};
            ASSERT_TRUE(session.pump_frozen(100'000, image).result.ok());
        }
        ASSERT_TRUE(image);
        EXPECT_EQ(image->content_identity(), expected->content_identity());
    }
    world.reset();
}

TEST_F(FarWorldFrozenComposeTest, NonYieldingCoverageAndSynchronousComposeDoNotSpendFrameWork) {
    ASSERT_NO_FATAL_FAILURE(Capture(WorldStreamingState{}));
    World::FarFrozenFrameWork frame{10, 20};
    auto bounded = limits;
    bounded.frame_work = &frame;

    ASSERT_TRUE(producer.start_coverage(world, {Request().key, {}}, policy, bounded).ok());
    World::FarVolumeRequest discovered;
    while (producer.frozen_active())
        ASSERT_TRUE(producer.pump_coverage(4096, discovered).result.ok());
    EXPECT_EQ(frame.full, 10u);
    EXPECT_EQ(frame.records, 20u);

    std::shared_ptr<const World::FarFrozenObservation> synced;
    ASSERT_TRUE(producer.compose_frozen(*world, Request(), policy, bounded, pool, synced).ok());
    ASSERT_TRUE(synced);
    EXPECT_EQ(frame.full, 10u);
    EXPECT_EQ(frame.records, 20u);

    // Control: resumable owner-held capture does debit and yield on frame_work.
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, bounded, pool).ok());
    std::shared_ptr<const World::FarFrozenObservation> resumable;
    const auto step = producer.pump_frozen(4096, resumable);
    ASSERT_TRUE(step.result.ok());
    EXPECT_EQ(step.work, 10u);
    EXPECT_EQ(frame.full, 0u);
    producer.cancel_frozen();
}

TEST_F(FarWorldFrozenComposeTest, ColdRowStopsAtSharedSampleLimit) {
    ASSERT_NO_FATAL_FAILURE(Capture(WorldStreamingState{}));
    std::shared_ptr<const World::FarFrozenObservation> output;
    ASSERT_TRUE(Compose(output).ok());
    const auto original = output;
    const auto bytes = pool->used();
    World::FarFrozenCaptureWork transaction({100'000, 7, 200'000});
    limits.work = &transaction;
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
    const auto result = producer.pump_frozen(100'000, output);
    EXPECT_EQ(result.result.capture, World::FarFrozenCaptureError::WorkLimit);
    EXPECT_EQ(transaction.counts().density, 7u);
    EXPECT_FALSE(producer.frozen_active());
    EXPECT_EQ(output, original);
    EXPECT_EQ(pool->used(), bytes);
}

TEST_F(FarWorldFrozenComposeTest, ColdColumnsCannotCrossSourcePublications) {
    const auto water = std::make_shared<Chunk>(IVec3{0, 0, 0});
    water->set_state(ChunkState::Idle);
    water->set_water_authority();
    water->current_water_resolution.store(4);
    water->water_bed_mm.assign(16, 1000);
    water->water_depth_mm.assign(16, 2000);
    producer.changes()->membership(water, false, true);
    ASSERT_NO_FATAL_FAILURE(Capture(WorldStreamingState{}));
    auto columns = producer.retain_coverage_columns(world);
    ASSERT_TRUE(columns);
    ASSERT_TRUE(producer.start_coverage(world, {Request().key, {}}, policy, limits).ok());
    World::FarVolumeRequest discovered;
    while (producer.frozen_active())
        ASSERT_TRUE(producer.pump_coverage(257, discovered).result.ok());

    const auto serial = producer.capture()->serial;
    water->water_depth_mm.assign(16, 7000);
    const std::array<Save::AuthorityWindow, 1> windows{{{-34, 66, -34, 34}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().latest_ready);
    ASSERT_NE(producer.capture()->serial, serial);
    std::shared_ptr<const World::FarFrozenObservation> expected, output;
    ASSERT_TRUE(Compose(expected).ok());
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
    while (producer.frozen_active())
        ASSERT_TRUE(producer.pump_frozen(257, output).result.ok());
    ASSERT_TRUE(output);
    EXPECT_EQ(output->WaterSample(0, 4, 4),
              (std::optional<World::FarFrozenWaterSample>{{true, 8}}));
    EXPECT_EQ(output->content_identity(), expected->content_identity());
}

TEST_F(FarWorldFrozenComposeTest, UncapturedGapRefusesBeforeComposition) {
    ASSERT_NO_FATAL_FAILURE(Capture(WorldStreamingState{}));
    std::shared_ptr<const World::FarFrozenObservation> image;
    ASSERT_TRUE(Compose(image).ok());
    const auto accepted = image;
    std::array<Save::AuthorityWindow, 2> windows{};
    ASSERT_TRUE(Producer::source_window({1, 0, 0}, windows[0]));
    ASSERT_TRUE(Producer::source_window({1, 2, 0}, windows[1]));
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(producer.capture_status().latest_ready);
    const auto baseline = pool->used();
    EXPECT_EQ(Compose(image, 1).source, Producer::Error::InvalidWindow);
    EXPECT_EQ(image, accepted);
    EXPECT_EQ(pool->used(), baseline);
}

TEST_F(FarWorldFrozenComposeTest, FittingTileReadsPreserveFrozenAuthorityBytes) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({1, 0, 1}, 2)));
    ASSERT_TRUE(disk.insert_chunk(Edited({34, 0, 1}, 3)));
    std::array<Save::AuthorityWindow, 2> windows{};
    ASSERT_TRUE(Producer::source_window({1, 0, 0}, windows[0]));
    ASSERT_TRUE(Producer::source_window({1, 1, 0}, windows[1]));
    for (std::size_t count = 1; count <= windows.size(); ++count) {
        SCOPED_TRACE(count);
        ASSERT_NO_FATAL_FAILURE(Capture(disk));
        auto rectangle = windows[0];
        rectangle.max_chunk_x = windows[count - 1].max_chunk_x;
        ASSERT_TRUE(producer.request_capture({&rectangle, 1}));
        producer.pump_capture();
        producer.pump_capture();
        std::array<std::shared_ptr<const World::FarFrozenObservation>, 2> before{};
        for (std::size_t tile = 0; tile < count; ++tile) {
            ASSERT_TRUE(Compose(before[tile], static_cast<std::int64_t>(tile)).ok());
        }
        ASSERT_TRUE(producer.request_capture({windows.data(), count}));
        producer.pump_capture();
        producer.pump_capture();
        for (std::size_t tile = 0; tile < count; ++tile) {
            std::shared_ptr<const World::FarFrozenObservation> after;
            ASSERT_TRUE(Compose(after, static_cast<std::int64_t>(tile)).ok());
            ASSERT_NE(after, nullptr);
            ASSERT_NE(before[tile], nullptr);
            EXPECT_EQ(after->content_identity(), before[tile]->content_identity());
            EXPECT_EQ(after->payload_bytes(), before[tile]->payload_bytes());
            // Compare every captured scalar bit, including both density layers
            // and the rectangular normal halo, through immutable public access.
            const auto origin = static_cast<std::int64_t>(tile) * 512;
            for (std::int64_t z = -4; z <= 516; z += 4) {
                for (std::int64_t x = origin - 4; x <= origin + 516; x += 4) {
                    const auto old_height = before[tile]->Height(1, x, z);
                    const auto new_height = after->Height(1, x, z);
                    if (old_height && new_height) {
                        EXPECT_EQ(std::bit_cast<std::uint32_t>(*old_height),
                                  std::bit_cast<std::uint32_t>(*new_height));
                    } else {
                        FAIL() << "missing captured height";
                    }
                    const auto old_water = before[tile]->WaterSample(0, x, z);
                    const auto new_water = after->WaterSample(0, x, z);
                    if (old_water && new_water) {
                        EXPECT_EQ(old_water->wet, new_water->wet);
                        EXPECT_EQ(std::bit_cast<std::uint32_t>(old_water->surface_height),
                                  std::bit_cast<std::uint32_t>(new_water->surface_height));
                    } else {
                        FAIL() << "missing captured water";
                    }
                    for (std::int64_t y = -20; y <= 20; y += 4) {
                        for (const bool pristine : {false, true}) {
                            const auto old_sample = before[tile]->Sample(1, {x, y, z}, pristine);
                            const auto new_sample = after->Sample(1, {x, y, z}, pristine);
                            if (old_sample && new_sample) {
                                EXPECT_EQ(std::bit_cast<std::uint32_t>(old_sample->density),
                                          std::bit_cast<std::uint32_t>(new_sample->density));
                                EXPECT_EQ(old_sample->material, new_sample->material);
                            } else {
                                FAIL() << "missing captured density";
                            }
                        }
                    }
                }
            }
        }
    }
}

TEST_F(FarWorldFrozenComposeTest, CompositionScratchAdmissionPreservesAcceptedImage) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> image;
    ASSERT_TRUE(Compose(image).ok());
    const auto accepted = image;
    const auto source_bytes = source_memory->used(), frozen_bytes = pool->used();
    source_memory->RefuseAttemptsFrom(source_memory->attempts());
    const auto refused = Compose(image);
    EXPECT_EQ(refused.source, Producer::Error::AllocationFailure);
    EXPECT_EQ(image, accepted);
    EXPECT_EQ(source_memory->used(), source_bytes);
    EXPECT_EQ(pool->used(), frozen_bytes);
    source_memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    EXPECT_TRUE(Compose(image).ok());
    EXPECT_EQ(source_memory->used(), source_bytes);
}

TEST_F(FarWorldFrozenComposeTest, SharedDomainRetainsOnlyTheExistingFrozenImageCharge) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    const auto source_bytes = source_memory->used();
    EXPECT_GT(source_bytes, 0u);
    const auto independent_pool = pool;
    std::shared_ptr<const World::FarFrozenObservation> independent;
    ASSERT_TRUE(Compose(independent).ok());
    const auto frozen_bytes = independent_pool->used();
    EXPECT_GT(frozen_bytes, independent->payload_bytes());
    pool = source_memory;
    std::shared_ptr<const World::FarFrozenObservation> shared;
    ASSERT_TRUE(Compose(shared).ok());
    EXPECT_EQ(source_memory->used(), source_bytes + frozen_bytes);
    EXPECT_EQ(shared->content_identity(), independent->content_identity());
    shared.reset();
    EXPECT_EQ(source_memory->used(), source_bytes);
}

TEST_F(FarWorldFrozenComposeTest, ClimateFrequenciesInvalidateOnlyEnabledBiomePolicies) {
    auto dependencies = std::make_shared<World::WorldgenDependencySnapshot>();
    dependencies->biome_table = World::BiomeTable::Load(
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
        "data/common/biomes.json");
    ASSERT_TRUE(dependencies->biome_table.ok());
    ASSERT_FALSE(dependencies->biome_table.empty());
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    const auto check_policy = [&](int revision, bool enabled) {
        SCOPED_TRACE(testing::Message() << "revision " << revision << " biomes " << enabled);
        auto params = world->get_params();
        params.surface_sampling_revision = revision;
        params.biomes_enabled = enabled;
        // Distinct frequencies expose reversed fields in the incremental identity.
        params.temperature_frequency = 0.01f;
        params.humidity_frequency = 0.005f;
        params.worldgen_dependencies = dependencies;
        world->set_params(params);
        policy.pristine_identity =
            World::WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, 4);
        ASSERT_NE(policy.pristine_identity, 0u);
        std::shared_ptr<const World::FarFrozenObservation> image;
        const auto initial = Compose(image);
        ASSERT_EQ(initial.source, Producer::Error::None);
        ASSERT_EQ(initial.capture, World::FarFrozenCaptureError::None);
        ASSERT_TRUE(image);
        const auto accepted = image;
        for (const bool temperature : {true, false}) {
            auto changed = params;
            if (temperature) {
                changed.temperature_frequency *= 2;
            } else {
                changed.humidity_frequency *= 2;
            }
            world->set_params(changed);
            const auto identity =
                World::WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, 4);
            const auto result = Compose(image);
            if (enabled) {
                EXPECT_NE(identity, policy.pristine_identity);
                EXPECT_EQ(result.capture, World::FarFrozenCaptureError::IdentityMismatch);
                EXPECT_EQ(image, accepted);
            } else {
                EXPECT_EQ(identity, policy.pristine_identity);
                EXPECT_TRUE(result.ok());
                ASSERT_TRUE(image);
                EXPECT_EQ(image->content_identity(), accepted->content_identity());
            }
            world->set_params(params);
        }
    };
    for (const int revision :
         {1, Systems::kSurfaceSamplingRevision, Systems::kClimateTerrainRevision}) {
        check_policy(revision, false);
        check_policy(revision, true);
    }
}

TEST_F(FarWorldFrozenComposeTest, OwnedSessionLayersComposeTerrainWaterAndDryWithoutRereading) {
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(Edited({0, 0, 0}, 3)));
    ASSERT_TRUE(disk.insert_chunk(Edited({2, 0, 0}, 6)));
    auto live = Edited({0, 0, 0}, 9);
    auto parked = Edited({1, 0, 0}, 8);
    live->set_water_authority();
    live->current_water_resolution.store(4);
    live->water_bed_mm.assign(16, 1000);
    live->water_depth_mm.assign(16, 2000);
    producer.changes()->membership(live, false, true);
    producer.changes()->membership(parked, true, true);
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    live->sdf_data.assign(live->sdf_data.size(), 20);
    live->water_depth_mm.assign(16, 7000);
    parked->sdf_data.assign(parked->sdf_data.size(), 21);
    std::shared_ptr<const World::FarFrozenObservation> image;
    const auto result = Compose(image);
    ASSERT_TRUE(result.ok()) << static_cast<int>(result.capture);
    ASSERT_TRUE(image);
    EXPECT_EQ(image->use(), World::FarFrozenUse::SessionRender);
    EXPECT_EQ(image->durable_identity().generation, producer.capture()->committed.generation);
    EXPECT_EQ(image->Sample(1, {4, 4, 4}), (std::optional<World::FarVolumeSample>{{9, 0}}));
    EXPECT_EQ(image->Sample(1, {20, 4, 4}), (std::optional<World::FarVolumeSample>{{8, 0}}));
    EXPECT_EQ(image->Sample(1, {36, 4, 4}), (std::optional<World::FarVolumeSample>{{6, 0}}));
    EXPECT_EQ(image->WaterSample(0, 4, 4), (std::optional<World::FarFrozenWaterSample>{{true, 3}}));
    EXPECT_EQ(image->WaterSample(0, 100, 100),
              (std::optional<World::FarFrozenWaterSample>{{false, 0}}));
    const auto fingerprint = image->content_identity();
    producer.invalidate_source();
    EXPECT_EQ(image->content_identity(), fingerprint);
    EXPECT_EQ(image->Sample(1, {4, 4, 4}), (std::optional<World::FarVolumeSample>{{9, 0}}));
}

TEST_F(FarWorldFrozenComposeTest, NegativeOffLatticeSharedConflictRefusesWithoutReplacingImage) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> image;
    ASSERT_TRUE(Compose(image, -1).ok());
    producer.changes()->membership(Edited({-2, 0, 0}, 1), false, true);
    auto neighbour = Edited({-1, 0, 0}, 1);
    producer.changes()->membership(neighbour, false, true);
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(Compose(image, -1).ok());
    const auto accepted = image;
    // The requested four-metre grid never visits this shared node.
    neighbour->sdf_data[(CHUNK_SIZE_X + 1) * (1 + CHUNK_SIZE_Y + 1)] = 2;
    neighbour->mark_voxel_data_dirty();
    producer.pump_capture();
    producer.pump_capture();
    const auto bytes = pool->used();
    const auto result = Compose(image, -1);
    EXPECT_EQ(result.source, Producer::Error::AuthorityUnavailable);
    EXPECT_EQ(image, accepted);
    EXPECT_EQ(pool->used(), bytes);
}

TEST_F(FarWorldFrozenComposeTest, IntegerWaterLayersUseDryOverridesHalfOpenEdgesAndBaseProjection) {
    const auto water_chunk = [](const IVec3& coords, std::int32_t bed, std::int32_t depth) {
        auto chunk = Edited(coords);
        chunk->set_water_authority();
        chunk->current_water_resolution.store(4);
        chunk->water_bed_mm.assign(16, bed);
        chunk->water_depth_mm.assign(16, depth);
        return chunk;
    };
    WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(water_chunk({0, 0, 0}, 5000, 1000)));
    auto committed = water_chunk({2, 0, 0}, 6000, 1000);
    committed->water_depth_mm[0] = 0;
    ASSERT_TRUE(disk.insert_chunk(committed));
    producer.changes()->membership(water_chunk({0, 0, 0}, 9000, 0), false, true);
    auto parked = water_chunk({1, 0, 0}, 7000, 1000);
    parked->water_depth_mm[0] = 0;
    producer.changes()->membership(parked, true, true);
    producer.changes()->membership(water_chunk({-1, 0, 0}, -3000, 1000), false, true);
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> image;
    ASSERT_TRUE(Compose(image).ok());
    EXPECT_EQ(image->WaterSample(0, 4, 4),
              (std::optional<World::FarFrozenWaterSample>{{false, 9}}));
    EXPECT_EQ(image->WaterSample(0, 16, 0),
              (std::optional<World::FarFrozenWaterSample>{{false, 7}}));
    EXPECT_EQ(image->WaterSample(0, 32, 0),
              (std::optional<World::FarFrozenWaterSample>{{false, 6}}));
    EXPECT_EQ(image->WaterSample(0, 16, 4),
              (std::optional<World::FarFrozenWaterSample>{{true, 8}}));
    EXPECT_EQ(image->WaterSample(0, 36, 4),
              (std::optional<World::FarFrozenWaterSample>{{true, 7}}));
    EXPECT_EQ(image->WaterSample(0, -4, 4),
              (std::optional<World::FarFrozenWaterSample>{{true, -2}}));
    auto params = world->get_params();
    params.height_offset = -1;
    world->set_params(params);
    policy.pristine_identity =
        World::WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, 4);
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    ASSERT_TRUE(Compose(image).ok());
    EXPECT_EQ(image->WaterSample(0, 100, 100),
              (std::optional<World::FarFrozenWaterSample>{{true, SEA_LEVEL}}));
}

TEST_F(FarWorldFrozenComposeTest, PartialAndAmbiguousExpectedWaterRefusesInsteadOfBecomingBase) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> image;
    ASSERT_TRUE(Compose(image).ok());
    const auto accepted = image;
    auto chunk = Edited({0, 0, 0});
    chunk->set_water_authority();
    chunk->current_water_resolution.store(4);
    chunk->water_bed_mm.assign(16, 1000);
    chunk->water_depth_mm.assign(15, 0);
    producer.changes()->membership(chunk, false, true);
    producer.pump_capture();
    EXPECT_EQ(Compose(image).source, Producer::Error::WaterUnavailable);
    EXPECT_EQ(image, accepted);
    chunk->water_depth_mm.assign(16, 0);
    chunk->mark_water_state_dirty();
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_TRUE(Compose(image).ok());
    ASSERT_TRUE(disk.insert_chunk(chunk));
    auto other = Edited({0, 1, 0});
    other->set_water_authority();
    other->current_water_resolution.store(4);
    other->water_bed_mm.assign(16, 1000);
    other->water_depth_mm.assign(16, 0);
    ASSERT_TRUE(disk.insert_chunk(other));
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    const auto dry = image;
    EXPECT_EQ(Compose(image).source, Producer::Error::WaterUnavailable);
    EXPECT_EQ(image, dry);
}

TEST_F(FarWorldFrozenComposeTest, HaloIdentityWorkAndMemoryRefusalsPreserveAcceptedOutput) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> image;
    ASSERT_TRUE(Compose(image).ok());
    EXPECT_EQ(image->WaterCapability(0), World::FarFrozenWaterCapability::ExplicitlyDry);
    const auto accepted = image;
    const auto bytes = pool->used();
    EXPECT_EQ(Compose(image, 2).source, Producer::Error::InvalidWindow);
    auto request = Request();
    request.field_identity ^= 1;
    EXPECT_EQ(producer.compose_frozen(*world, request, policy, limits, pool, image).capture,
              World::FarFrozenCaptureError::IdentityMismatch);
    world->set_seed(2);
    EXPECT_EQ(Compose(image).capture, World::FarFrozenCaptureError::IdentityMismatch);
    world->set_seed(1337);
    for (unsigned cap = 0; cap < 4; ++cap) {
        auto limited = limits;
        if (cap == 0) {
            limited.max_height_samples = 1;
        } else if (cap == 1) {
            limited.max_density_samples = 1;
        } else if (cap == 2) {
            limited.max_water_samples = 1;
        } else {
            limited.max_bytes = 1;
        }
        const auto attempts = pool->attempts();
        EXPECT_EQ(producer.compose_frozen(*world, Request(), policy, limited, pool, image).capture,
                  cap == 3 ? World::FarFrozenCaptureError::ByteLimit
                           : World::FarFrozenCaptureError::WorkLimit);
        EXPECT_EQ(pool->attempts(), attempts);
        EXPECT_EQ(image, accepted);
        EXPECT_EQ(pool->used(), bytes);
    }
    auto refused = std::make_shared<World::FarVolumeMemoryPool>(0);
    EXPECT_EQ(producer.compose_frozen(*world, Request(), policy, limits, refused, image).capture,
              World::FarFrozenCaptureError::ByteLimit);
    EXPECT_EQ(image, accepted);
    producer.invalidate_source();
    EXPECT_EQ(Compose(image).source, Producer::Error::AuthorityUnavailable);
    EXPECT_EQ(image, accepted);
}
} // namespace

TEST_F(FarWorldSourceCaptureTest, InjectedSourceExpiryBeforeAndAfterReadPreservesServing) {
    ASSERT_NO_FATAL_FAILURE(Request());
    producer.pump_capture();
    producer.pump_capture();
    const auto* accepted = producer.capture();
    ASSERT_NE(accepted, nullptr);
    struct Clock {
        mutable std::uint64_t ticks = 0;
        static std::uint64_t Now(const void* context) noexcept {
            return static_cast<const Clock*>(context)->ticks++;
        }
    } clock;
    for (std::uint64_t expiry = 0; expiry < 4; ++expiry) {
        clock.ticks = 0;
        ASSERT_TRUE(producer.configure_capture({reads, 4, {Clock::Now, &clock, expiry + 1}}));
        ASSERT_NO_FATAL_FAILURE(Request());
        producer.pump_capture();
        producer.pump_capture();
        EXPECT_EQ(producer.capture_status().error, Producer::Error::SourceReadExpired);
        EXPECT_EQ(producer.capture(), accepted);
        EXPECT_FALSE(producer.capture_status().active);
        EXPECT_FALSE(producer.capture_status().latest_ready);
    }
    // Remove the borrowed clock before its owner leaves scope.
    ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
    ASSERT_NO_FATAL_FAILURE(Request());
    producer.pump_capture();
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::None);
    EXPECT_NE(producer.capture(), accepted);
}

TEST_F(FarWorldFrozenComposeTest, BaseWaterAndSharedTransactionsChargeExactSamplingWork) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    const auto tier = World::FarTierAt(1);
    ASSERT_TRUE(tier.has_value());
    if (!tier.has_value()) {
        return;
    }
    const std::uint64_t side = tier->tile_edge_meters / tier->sample_spacing_meters + 3;
    const auto columns = side * side;
    const std::uint64_t vertical = 32 / tier->sample_spacing_meters + 3;
    const World::FarFrozenCaptureWork::Counts exact{
        2 * columns, 4 * columns * vertical, 4 * columns};
    for (unsigned cap = 0; cap < 3; ++cap) {
        World::FarFrozenCaptureWork::Counts aggregate{
            2 * exact.height, 2 * exact.density, 2 * exact.water};
        if (cap == 0) {
            --aggregate.height;
        } else if (cap == 1) {
            --aggregate.density;
        } else {
            --aggregate.water;
        }
        World::FarFrozenCaptureWork work(aggregate);
        auto bounded = limits;
        bounded.work = &work;
        std::shared_ptr<const World::FarFrozenObservation> image;
        const auto compose = [&] {
            return producer.compose_frozen(*world, Request(), policy, bounded, pool, image);
        };
        ASSERT_TRUE(compose().ok());
        EXPECT_EQ(work.counts().height, exact.height);
        EXPECT_EQ(work.counts().density, exact.density);
        EXPECT_EQ(work.counts().water, exact.water);
        const auto accepted = image;
        const auto held = pool->used();
        const auto refusal = compose();
        EXPECT_EQ(refusal.source, Producer::Error::None);
        EXPECT_EQ(refusal.capture, World::FarFrozenCaptureError::WorkLimit);
        EXPECT_EQ(image, accepted);
        EXPECT_EQ(pool->used(), held);
        const auto charged = work.counts();
        EXPECT_EQ(cap == 0   ? charged.height
                  : cap == 1 ? charged.density
                             : charged.water,
                  cap == 0   ? aggregate.height
                  : cap == 1 ? aggregate.density
                             : aggregate.water);
    }
}

TEST_F(FarWorldFrozenComposeTest, SourceDeadlineContinuesThroughFrozenSampling) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> image;
    ASSERT_TRUE(Compose(image).ok());
    const auto accepted = image;
    const auto held = pool->used();
    struct Clock {
        mutable std::uint64_t ticks = 0;
        std::uint64_t step = 0;
        static std::uint64_t Now(const void* context) noexcept {
            const auto& value = *static_cast<const Clock*>(context);
            const auto result = value.ticks;
            value.ticks += value.step;
            return result;
        }
    } clock;
    ASSERT_TRUE(producer.configure_capture({reads, 4, {Clock::Now, &clock, 100}}));
    const std::array<Save::AuthorityWindow, 1> windows{{{-34, 66, -34, 34}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_EQ(producer.capture_status().error, Producer::Error::None);
    const auto source_serial = producer.capture()->serial;
    clock.step = 1;
    const auto result = Compose(image);
    EXPECT_EQ(result.source, Producer::Error::None);
    EXPECT_EQ(result.capture, World::FarFrozenCaptureError::DeadlineExceeded);
    EXPECT_EQ(image, accepted);
    EXPECT_EQ(pool->used(), held);
    EXPECT_EQ(producer.capture()->serial, source_serial);
    // The source is already accepted: this is capture expiry, not a read failure.
    EXPECT_EQ(producer.capture_status().error, Producer::Error::None);
    clock.step = 0;
    const auto attempts = pool->attempts();
    EXPECT_EQ(Compose(image).capture, World::FarFrozenCaptureError::DeadlineExceeded);
    EXPECT_EQ(pool->attempts(), attempts);
    EXPECT_EQ(image, accepted);
    ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    EXPECT_TRUE(Compose(image).ok());
}

TEST_F(FarWorldSourceCaptureTest,
       EachTransactionGetsFreshDeadlineAndOverflowRefusesBeforeAllocation) {
    std::uint64_t ticks = 0;
    const auto now = [](const void* context) noexcept {
        return *static_cast<const std::uint64_t*>(context);
    };
    ASSERT_TRUE(producer.configure_capture({reads, 4, {now, &ticks, 4}}));
    ASSERT_NO_FATAL_FAILURE(Request());
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_NE(producer.capture(), nullptr);
    EXPECT_EQ(producer.capture()->deadline.expires_at, 4u);
    const auto first_serial = producer.capture()->serial;
    ticks = 5;
    ASSERT_NO_FATAL_FAILURE(Request());
    producer.pump_capture();
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::None);
    EXPECT_EQ(producer.capture()->serial, first_serial + 1);
    EXPECT_EQ(producer.capture()->deadline.expires_at, 9u);
    const auto* accepted = producer.capture();
    ticks = std::numeric_limits<std::uint64_t>::max() - 2;
    ASSERT_NO_FATAL_FAILURE(Request());
    const auto attempts = source_limits.memory->attempts();
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::InvalidLimits);
    EXPECT_EQ(producer.capture(), accepted);
    EXPECT_EQ(source_limits.memory->attempts(), attempts);
    auto invalid = SourceCaptureClock();
    invalid.max_ticks = 0;
    EXPECT_FALSE(producer.configure_capture({reads, 4, invalid}));
    ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
    ASSERT_NO_FATAL_FAILURE(Request());
    producer.pump_capture();
    producer.pump_capture();
    EXPECT_EQ(producer.capture_status().error, Producer::Error::None);
}

namespace {
using namespace Luminumbra::World;
using Error = FarFrozenCaptureError;

FarFrozenCaptureLimits FrozenSamplingLimits() {
    return {64, 2'000'000, 8'000'000, 6'000'000, 64ULL * 1024 * 1024};
}
FarFrozenCaptureSource FrozenSamplingSource() {
    FarFrozenCaptureSource source;
    source.pristine.field_identity = 41;
    source.content_identity = 42;
    source.durable = {7, FarEditedImageState::Committed};
    source.pristine.numeric = FarVolumeNumericProfile::LegacySigned16;
    source.pristine.height = [](std::int64_t, std::int64_t) {
        return 0.25f;
    };
    source.pristine.density = [](const FarVolumePosition& p, float h, std::uint32_t, FarCaveMode) {
        return FarVolumeSample{float(p.y) - h, 3};
    };
    source.committed = [](std::uint8_t, const FarVolumePosition&) {
        return FarFrozenOverride<FarVolumeSample>{};
    };
    source.water = [](std::int64_t, std::int64_t) {
        return FarFrozenWaterSample{false, 0};
    };
    return source;
}
std::shared_ptr<FarVolumeMemoryPool> FrozenSamplingPool() {
    return std::make_shared<FarVolumeMemoryPool>(64ULL * 1024 * 1024);
}
FarFrozenTerrainOverride FrozenSamplingConstant(float value) {
    return [value](std::uint8_t, const FarVolumePosition&) {
        return FarFrozenOverride<FarVolumeSample>{FarFrozenPresence::Present, {value, 9}};
    };
}

TEST(FarFrozenObservation, TransactionCapsChargeActualLayersAcrossImagesBeforeCallbacks) {
    const FarFrozenRegion region{1, {{0, 0, 0}, {0, 0, 0}}};
    for (const auto use :
         {FarFrozenUse::Committed, FarFrozenUse::Preview, FarFrozenUse::SessionRender}) {
        for (unsigned cap = 0; cap < 3; ++cap) {
            auto source = FrozenSamplingSource();
            source.use = use;
            FarFrozenCaptureWork::Counts observed;
            source.pristine.height = [&](std::int64_t, std::int64_t) {
                ++observed.height;
                return 0.25f;
            };
            source.pristine.density =
                [&](const FarVolumePosition&, float, std::uint32_t, FarCaveMode) {
                    ++observed.density;
                    return FarVolumeSample{1, 3};
                };
            source.committed = source.live =
                source.parked = [&](std::uint8_t, const FarVolumePosition&) {
                    ++observed.density;
                    return FarFrozenOverride<FarVolumeSample>{};
                };
            source.water = [&](std::int64_t, std::int64_t) {
                ++observed.water;
                return FarFrozenWaterSample{};
            };
            source.live_water = source.parked_water = [&](std::int64_t, std::int64_t) {
                ++observed.water;
                return FarFrozenOverride<FarFrozenWaterSample>{};
            };
            const FarFrozenCaptureWork::Counts per_image{
                9,
                27u * (use == FarFrozenUse::Committed ? 2u : 4u),
                9u * (use == FarFrozenUse::Committed ? 1u : 3u)};
            FarFrozenCaptureWork::Counts caps{
                2 * per_image.height, 2 * per_image.density, 2 * per_image.water};
            if (cap == 0) {
                --caps.height;
            } else if (cap == 1) {
                --caps.density;
            } else {
                --caps.water;
            }
            FarFrozenCaptureWork work(caps);
            auto limits = FrozenSamplingLimits();
            limits.work = &work;
            auto pool = FrozenSamplingPool();
            std::shared_ptr<const FarFrozenObservation> image;
            ASSERT_EQ(CaptureFarFrozenObservation({&region, 1}, source, limits, pool, image),
                      Error::None);
            const auto accepted = image;
            const auto held = pool->used();
            EXPECT_EQ(CaptureFarFrozenObservation({&region, 1}, source, limits, pool, image),
                      Error::WorkLimit);
            EXPECT_EQ(image, accepted);
            EXPECT_EQ(pool->used(), held);
            const auto charged = work.counts();
            EXPECT_EQ(charged.height, observed.height);
            EXPECT_EQ(charged.density, observed.density);
            EXPECT_EQ(charged.water, observed.water);
            EXPECT_LE(observed.height, caps.height);
            EXPECT_LE(observed.density, caps.density);
            EXPECT_LE(observed.water, caps.water);
            EXPECT_EQ(cap == 0   ? observed.height
                      : cap == 1 ? observed.density
                                 : observed.water,
                      cap == 0   ? caps.height
                      : cap == 1 ? caps.density
                                 : caps.water);
        }
    }
}

TEST(FarFrozenObservation, SelectedLayersChargeOnlyCallbacksActuallyInvoked) {
    auto source = FrozenSamplingSource();
    source.use = FarFrozenUse::SessionRender;
    source.live = FrozenSamplingConstant(-1);
    source.live_water = [](std::int64_t, std::int64_t) {
        return FarFrozenOverride<FarFrozenWaterSample>{FarFrozenPresence::Present, {false, 0}};
    };
    source.parked = source.committed = [](std::uint8_t, const FarVolumePosition&) {
        ADD_FAILURE() << "Selected live terrain must stop resolution";
        return FarFrozenOverride<FarVolumeSample>{};
    };
    source.parked_water = [](std::int64_t, std::int64_t) {
        ADD_FAILURE() << "Selected live water must stop resolution";
        return FarFrozenOverride<FarFrozenWaterSample>{};
    };
    source.water = [](std::int64_t, std::int64_t) {
        ADD_FAILURE() << "Selected live water must stop base sampling";
        return FarFrozenWaterSample{};
    };
    FarFrozenCaptureWork work({18, 108, 18});
    auto limits = FrozenSamplingLimits();
    limits.work = &work;
    const FarFrozenRegion region{1, {{0, 0, 0}, {0, 0, 0}}};
    std::shared_ptr<const FarFrozenObservation> image;
    for (unsigned repeat = 0; repeat < 2; ++repeat) {
        ASSERT_EQ(
            CaptureFarFrozenObservation({&region, 1}, source, limits, FrozenSamplingPool(), image),
            Error::None);
    }
    EXPECT_EQ(work.counts().height, 18u);
    EXPECT_EQ(work.counts().density, 108u);
    EXPECT_EQ(work.counts().water, 18u);
}

TEST(FarFrozenObservation, SamplingDeadlineChecksEveryLayerAndPreservesAcceptedImage) {
    const FarFrozenRegion region{1, {{0, 0, 0}, {0, 0, 0}}};
    const auto clock = [](const void* context) noexcept {
        return *static_cast<const std::uint64_t*>(context);
    };
    for (unsigned layer = 0; layer < 8; ++layer) {
        auto source = FrozenSamplingSource();
        source.use = FarFrozenUse::SessionRender;
        std::uint64_t ticks = 0;
        const auto terrain = [&](std::uint8_t, const FarVolumePosition&) {
            return FarFrozenOverride<FarVolumeSample>{};
        };
        source.live = source.parked = terrain;
        const auto water = [&](std::int64_t, std::int64_t) {
            return FarFrozenOverride<FarFrozenWaterSample>{};
        };
        source.live_water = source.parked_water = water;
        std::shared_ptr<const FarFrozenObservation> image;
        auto pool = FrozenSamplingPool();
        ASSERT_EQ(
            CaptureFarFrozenObservation({&region, 1}, source, FrozenSamplingLimits(), pool, image),
            Error::None);
        const auto accepted = image;
        const auto held = pool->used();
        if (layer == 0) {
            source.pristine.height = [&](std::int64_t, std::int64_t) {
                ++ticks;
                return 0.25f;
            };
        } else if (layer == 1) {
            source.pristine.density =
                [&](const FarVolumePosition&, float, std::uint32_t, FarCaveMode) {
                    ++ticks;
                    return FarVolumeSample{1, 3};
                };
        } else if (layer < 5) {
            auto& callback = layer == 2   ? source.live
                             : layer == 3 ? source.parked
                                          : source.committed;
            callback = [&](std::uint8_t, const FarVolumePosition&) {
                ++ticks;
                return FarFrozenOverride<FarVolumeSample>{};
            };
        } else if (layer < 7) {
            auto& callback = layer == 5 ? source.live_water : source.parked_water;
            callback = [&](std::int64_t, std::int64_t) {
                ++ticks;
                return FarFrozenOverride<FarFrozenWaterSample>{};
            };
        } else {
            source.water = [&](std::int64_t, std::int64_t) {
                ++ticks;
                return FarFrozenWaterSample{};
            };
        }
        auto limits = FrozenSamplingLimits();
        limits.deadline = {clock, &ticks, 1};
        EXPECT_EQ(CaptureFarFrozenObservation({&region, 1}, source, limits, pool, image),
                  Error::DeadlineExceeded);
        EXPECT_EQ(ticks, 1u);
        EXPECT_EQ(image, accepted);
        EXPECT_EQ(pool->used(), held);
        const auto attempts = pool->attempts();
        EXPECT_EQ(CaptureFarFrozenObservation({&region, 1}, source, limits, pool, image),
                  Error::DeadlineExceeded);
        EXPECT_EQ(pool->attempts(), attempts);
        EXPECT_EQ(ticks, 1u);
    }
}

} // namespace

namespace {
TEST_F(FarWorldFrozenComposeTest, RetainedCompositionYieldsAndBoundsEverySamplingPump) {
    WorldStreamingState disk;
    auto edited = Edited({0, 0, 0}, 3);
    edited->set_water_authority();
    edited->current_water_resolution.store(4);
    edited->water_bed_mm.assign(16, 1000);
    edited->water_depth_mm.assign(16, 2000);
    producer.changes()->membership(edited, false, true);
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> expected;
    ASSERT_TRUE(Compose(expected).ok());
    World::FarFrozenCaptureWork charged({100'000, 2'000'000, 200'000});
    auto bounded = limits;
    bounded.work = &charged;
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, bounded, pool).ok());
    auto output = expected;
    const auto zero = producer.pump_frozen(0, output);
    EXPECT_EQ(zero.work, 0u);
    EXPECT_FALSE(zero.complete);
    EXPECT_EQ(output, expected);
    bool complete = false, yielded = false;
    std::uint64_t total = 0;
    for (unsigned pump = 0; pump < 4096 && !complete; ++pump) {
        const auto before = charged.counts();
        const auto result = producer.pump_frozen(257, output);
        const auto after = charged.counts();
        ASSERT_TRUE(result.result.ok());
        EXPECT_LE(result.work, 257u);
        EXPECT_LE(after.height - before.height + after.density - before.density + after.water -
                      before.water,
                  6 * result.work);
        total += result.work;
        complete = result.complete;
        if (!complete) {
            yielded = true;
            EXPECT_EQ(output, expected);
        }
    }
    ASSERT_TRUE(complete);
    EXPECT_TRUE(yielded);
    EXPECT_FALSE(producer.frozen_active());
    EXPECT_EQ(output->content_identity(), expected->content_identity());
    EXPECT_EQ(output->payload_bytes(), expected->payload_bytes());
    EXPECT_EQ(output->Sample(1, {4, 4, 4}), expected->Sample(1, {4, 4, 4}));
    EXPECT_EQ(output->WaterSample(0, 0, 0), expected->WaterSample(0, 0, 0));
    EXPECT_EQ(output->WaterBound(0), expected->WaterBound(0));
    // Sampling and hashing each retain progress. This minimum includes every
    // height, density, pristine/composed fingerprint and water fingerprint record.
    const std::uint64_t side = 131, columns = side * side, samples = columns * 11;
    EXPECT_GE(total, columns * 3 + samples * 3);
}

TEST_F(FarWorldFrozenComposeTest, CancelReleasesValidationSamplingAndFingerprintState) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    const auto source_bytes = source_memory->used();
    std::shared_ptr<const World::FarFrozenObservation> output;
    for (const std::uint64_t work : {0u, 1u, 64u, 250'000u}) {
        ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
        const auto result = producer.pump_frozen(work, output);
        ASSERT_TRUE(result.result.ok());
        EXPECT_FALSE(result.complete);
        EXPECT_FALSE(output);
        producer.cancel_frozen();
        EXPECT_FALSE(producer.frozen_active());
        EXPECT_EQ(source_memory->used(), source_bytes);
        EXPECT_EQ(pool->used(), 0u);
    }
    const std::weak_ptr<const Systems::SHIELD_WorldSystem> lifetime = world;
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
    world.reset();
    EXPECT_FALSE(lifetime.expired());
    EXPECT_TRUE(producer.pump_frozen(64, output).result.ok());
    producer.cancel_frozen();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(source_memory->used(), source_bytes);
    EXPECT_EQ(pool->used(), 0u);
}

TEST_F(FarWorldFrozenComposeTest, ChangedOrRetiredSourcesRefuseBeforeMoreReadsAndCanRestart) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> expected;
    ASSERT_TRUE(Compose(expected).ok());
    const auto frozen_bytes = pool->used();
    for (unsigned change = 0; change < 3; ++change) {
        World::FarFrozenCaptureWork work({100'000, 2'000'000, 200'000});
        auto bounded = limits;
        bounded.work = &work;
        ASSERT_TRUE(producer.start_frozen(world, Request(), policy, bounded, pool).ok());
        auto output = expected;
        ASSERT_TRUE(producer.pump_frozen(64, output).result.ok());
        const auto before = work.counts();
        if (change == 0) {
            producer.invalidate_source();
        } else if (change == 1) {
            world->set_seed(2);
        } else {
            const std::array<Save::AuthorityWindow, 1> windows{{{-34, 66, -34, 34}}};
            ASSERT_TRUE(producer.request_capture(windows));
            producer.pump_capture();
            producer.pump_capture();
        }
        const auto refused = producer.pump_frozen(64, output);
        EXPECT_EQ(refused.result.source,
                  change == 1 ? Producer::Error::None : Producer::Error::AuthorityUnavailable);
        EXPECT_EQ(refused.result.capture,
                  change == 1 ? World::FarFrozenCaptureError::IdentityMismatch
                              : World::FarFrozenCaptureError::None);
        EXPECT_FALSE(producer.frozen_active());
        EXPECT_EQ(output, expected);
        EXPECT_EQ(work.counts().height, before.height);
        EXPECT_EQ(work.counts().density, before.density);
        EXPECT_EQ(work.counts().water, before.water);
        EXPECT_EQ(pool->used(), frozen_bytes);
        world->set_seed(1337);
        ASSERT_NO_FATAL_FAILURE(Capture(disk));
    }
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
    std::shared_ptr<const World::FarFrozenObservation> restarted;
    const auto result = producer.pump_frozen(1'000'000, restarted);
    EXPECT_TRUE(result.result.ok());
    ASSERT_TRUE(result.complete);
    EXPECT_EQ(restarted->content_identity(), expected->content_identity());
}

TEST_F(FarWorldFrozenComposeTest, RetainedCopiesIgnoreSubsequentLiveEditsAndRetirement) {
    WorldStreamingState disk;
    auto chunk = Edited({0, 0, 0}, 3);
    producer.changes()->membership(chunk, false, true);
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    std::shared_ptr<const World::FarFrozenObservation> expected;
    ASSERT_TRUE(Compose(expected).ok());
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
    std::shared_ptr<const World::FarFrozenObservation> output;
    ASSERT_TRUE(producer.pump_frozen(16, output).result.ok());
    chunk->sdf_data.assign(chunk->sdf_data.size(), 99);
    chunk->mark_voxel_data_dirty();
    producer.changes()->membership(chunk, false, false);
    chunk.reset();
    const auto result = producer.pump_frozen(1'000'000, output);
    EXPECT_TRUE(result.result.ok());
    ASSERT_TRUE(result.complete);
    EXPECT_EQ(output->content_identity(), expected->content_identity());
    EXPECT_EQ(output->Sample(1, {4, 4, 4}), expected->Sample(1, {4, 4, 4}));
}

TEST_F(FarWorldFrozenComposeTest, EverySharedNeighbourConflictRefusesAcrossValidationYields) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    const auto center = Edited({0, 0, 0});
    producer.changes()->membership(center, false, true);
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0 && dz == 0) {
                    continue;
                }
                SCOPED_TRACE((testing::Message() << dx << ',' << dy << ',' << dz));
                auto neighbour = Edited({dx, dy, dz});
                const auto x = dx == 0 ? 1 : std::max(0, dx) * CHUNK_SIZE_X - dx * CHUNK_SIZE_X;
                const auto y = dy == 0 ? 1 : std::max(0, dy) * CHUNK_SIZE_Y - dy * CHUNK_SIZE_Y;
                const auto z = dz == 0 ? 1 : std::max(0, dz) * CHUNK_SIZE_Z - dz * CHUNK_SIZE_Z;
                const auto index =
                    static_cast<std::size_t>(x + (CHUNK_SIZE_X + 1) * (y + (CHUNK_SIZE_Y + 1) * z));
                neighbour->sdf_data[index] = 2;
                producer.changes()->membership(neighbour, false, true);
                producer.pump_capture();
                producer.pump_capture();
                ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
                std::shared_ptr<const World::FarFrozenObservation> output;
                const auto first = producer.pump_frozen(17, output);
                ASSERT_TRUE(first.result.ok());
                EXPECT_FALSE(first.complete);
                Producer::FrozenPump refused;
                for (unsigned pump = 0; pump < 1024 && producer.frozen_active(); ++pump) {
                    refused = producer.pump_frozen(31, output);
                    EXPECT_LE(refused.work, 31u);
                }
                EXPECT_EQ(refused.result.source, Producer::Error::AuthorityUnavailable);
                EXPECT_FALSE(producer.frozen_active());
                EXPECT_FALSE(output);
                EXPECT_EQ(pool->used(), 0u);
                producer.changes()->membership(neighbour, false, false);
            }
        }
    }
}
} // namespace

namespace {
TEST_F(FarWorldFrozenComposeTest, RetainedCompositionDeadlineAndAllocationRefusalsReleaseState) {
    WorldStreamingState disk;
    ASSERT_NO_FATAL_FAILURE(Capture(disk));
    const auto source_bytes = source_memory->used();
    std::shared_ptr<const World::FarFrozenObservation> output;
    std::uint64_t ticks = 0;
    auto bounded = limits;
    bounded.deadline = {
        [](const void* context) noexcept { return *static_cast<const std::uint64_t*>(context); },
        &ticks,
        1};
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, bounded, pool).ok());
    ASSERT_TRUE(producer.pump_frozen(64, output).result.ok());
    ticks = 1;
    EXPECT_EQ(producer.pump_frozen(64, output).result.capture,
              World::FarFrozenCaptureError::DeadlineExceeded);
    EXPECT_FALSE(output);
    EXPECT_FALSE(producer.frozen_active());
    EXPECT_EQ(pool->used(), 0u);
    EXPECT_EQ(source_memory->used(), source_bytes);
    source_memory->RefuseAttemptsFrom(source_memory->attempts());
    EXPECT_EQ(producer.start_frozen(world, Request(), policy, limits, pool).source,
              Producer::Error::AllocationFailure);
    EXPECT_FALSE(producer.frozen_active());
    EXPECT_EQ(source_memory->used(), source_bytes);
    source_memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    ASSERT_TRUE(producer.start_frozen(world, Request(), policy, limits, pool).ok());
    source_memory->RefuseAttemptsFrom(source_memory->attempts());
    EXPECT_EQ(producer.pump_frozen(128, output).result.source, Producer::Error::AllocationFailure);
    EXPECT_FALSE(output);
    EXPECT_FALSE(producer.frozen_active());
    EXPECT_EQ(source_memory->used(), source_bytes);
    EXPECT_EQ(pool->used(), 0u);
    source_memory->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(producer.start_frozen({}, Request(), policy, limits, pool).source,
              Producer::Error::AuthorityUnavailable);
    EXPECT_FALSE(producer.frozen_active());
    EXPECT_EQ(producer.pump_frozen(1, output).result.source, Producer::Error::AuthorityUnavailable);
    EXPECT_EQ(source_memory->used(), source_bytes);
}
} // namespace
