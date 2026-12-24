// Durable residency (S3): with set_durable_residency(true), an edited (LoadedOrEdited)
// chunk that streams out of the radius is PARKED as normalized sim truth instead of
// being erased, and returns byte-identically when the anchor comes back. Pristine
// (regenerable) chunks are never parked. A parked-bytes budget that is too small keeps
// dirty chunks resident and requests a persistence save. Also pins the chunk-level
// contracts the parking path relies on (normalize_for_park, the water revision and the
// water-authority promotion).
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../support/UniqueTempPath.h"
#include "../support/WorldgenTestData.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_client/app/SessionExit.h"
#include "luminumbra_client/rendering/FarWorldSessionLimits.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/FarAuthorityOverlay.h"
#include "luminumbra_common/world/FarFrozenObservation.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/StreamingBounds.h"

namespace fs = std::filesystem;

namespace {

using Luminumbra::Chunk;
using Luminumbra::ChunkSdfProvenance;
using Luminumbra::ChunkState;
using Luminumbra::IVec3;
using Luminumbra::JobSystem;
using Luminumbra::Vec3;
using Luminumbra::Systems::SHIELD_WorldSystem;
using Luminumbra::world::GameSession;

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

// FNV-1a-64 over a raw byte span (the meshing_hardening_test helper).
constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

std::uint64_t Fnv1a64(const void* data, std::size_t size) {
    std::uint64_t hash = kFnvOffsetBasis;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<std::uint64_t>(bytes[i]);
        hash *= kFnvPrime;
    }
    return hash;
}

template<typename T>
std::uint64_t HashVec(const std::vector<T>& v) {
    return Fnv1a64(v.data(), v.size() * sizeof(T));
}

// Temp root containing the world preset and its simulation dependencies.
// The root is unique per fixture instance so concurrent common_tests processes
// never share (or clobber) a directory. The destructor removes the tree.
class HeadlessRoot {
public:
    HeadlessRoot() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = fs::temp_directory_path() /
                ("luminumbra_durable_residency_test_" + std::to_string(stamp));
        fs::create_directories(root_ / "worlds" / "atlas" / "presets");
        fs::copy_file(fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds" / "atlas" / "presets" /
                          "default.json",
                      root_ / "worlds" / "atlas" / "presets" / "default.json");
        Luminumbra::TestSupport::CopyWorldgenTestData(LUMINUMBRA_SOURCE_ROOT, root_);
    }
    ~HeadlessRoot() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    [[nodiscard]] std::string root_string() const {
        return root_.string() + static_cast<char>(fs::path::preferred_separator);
    }

private:
    fs::path root_;
};

// Streaming cap in chunks (debug_set_streaming_radius_cap). Small enough that the
// far anchor evicts everything the spawn settle made resident.
constexpr int kStreamRadiusCap = 8;
// Far anchor distance in chunks along X: well outside radius + 2 of the spawn anchor.
constexpr float kFarChunks = 40.0f;
constexpr int kSettleIterations = 40;
constexpr int kReturnIterations = 60;

// One headless world per TEST. Member order: root outlives the session, the job
// system outlives the session, and the destructor tears the session down before
// shutting the job system down.
class DurableFixture {
public:
    explicit DurableFixture(bool durable, bool active_regions = false, bool high_res = true) {
        jobs.startup();
        // Residency fixtures drive frame water explicitly, outside regional cadence.
        session = std::make_unique<GameSession>(GameSession::AuthorityProfileOptions{},
                                                GameSession::AuthorityProfileTestOnly{});
        session->SetActiveRegionsEnabled(active_regions);
        session->SetWaterHighResEnabled(high_res);
        session->SetJobSystem(&jobs);
        session->SetRootPath(root.root_string());
        created = session->CreateWorld("DurableResidency", "12345", "default");
        if (!created) {
            error = "CreateWorld failed";
            return;
        }
        world = session->GetWorldSystem();
        if (world == nullptr) {
            created = false;
            error = "no world system";
            return;
        }
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        if (!active_regions) {
            world->set_durable_residency(durable);
        }
        physics = session->GetPhysicsSystem();
        spawn = session->GetMetadata().spawnPoint;
    }
    ~DurableFixture() {
        session.reset();
        jobs.shutdown();
    }
    DurableFixture(const DurableFixture&) = delete;
    DurableFixture& operator=(const DurableFixture&) = delete;

    Vec3 AnchorAt(float x, float z) {
        return Vec3(x, world->GetTerrainHeightAt(x, z) + 2.0f, z);
    }
    Vec3 SpawnAnchor() {
        return AnchorAt(spawn.x, spawn.z);
    }
    Vec3 FarAnchor() {
        return AnchorAt(spawn.x + kFarChunks * static_cast<float>(Luminumbra::CHUNK_SIZE_X),
                        spawn.z);
    }
    Vec3 SpawnSurfacePoint() {
        return Vec3(spawn.x, world->GetTerrainHeightAt(spawn.x, spawn.z), spawn.z);
    }

    void Settle(const Vec3& anchor, int iterations) {
        for (int i = 0; i < iterations; ++i) {
            world->update(session->GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
        }
    }

    // Select an actual voxel edit among the settled residents. Loaded or water-authoritative
    // chunks can be clean; choosing by provenance would not identify the edit under test.
    std::shared_ptr<Chunk> EditAtSpawnAndFindEdited(int* modified_count = nullptr) {
        const auto before = world->snapshot_streamed_chunks();
        std::map<const Chunk*, std::uint32_t> revisions;
        for (const auto& chunk : before)
            if (chunk)
                revisions.emplace(chunk.get(), chunk->voxel_revision());
        const int modified = world->EditTerrainVoxel(SpawnSurfacePoint(), 3.0f, false, physics);
        if (modified_count)
            *modified_count = modified;
        if (modified <= 0)
            return nullptr;
        for (const auto& chunk : world->snapshot_streamed_chunks()) {
            if (!chunk)
                continue;
            const auto previous = revisions.find(chunk.get());
            if (previous != revisions.end() && chunk->voxel_revision() > previous->second)
                return chunk;
        }
        return nullptr;
    }

    HeadlessRoot root;
    JobSystem jobs;
    std::unique_ptr<GameSession> session;
    SHIELD_WorldSystem* world = nullptr;
    Luminumbra::Systems::PhysicsSystem* physics = nullptr;
    Vec3 spawn{};
    bool created = false;
    std::string error;
};

bool Contains(const std::vector<std::shared_ptr<Chunk>>& chunks, const Chunk* target) {
    return std::any_of(chunks.begin(), chunks.end(), [target](const auto& chunk) {
        return chunk.get() == target;
    });
}

void ExpectSameCalmWaterFields(const Chunk& chunk, const Chunk& expected) {
    EXPECT_EQ(chunk.water_bed_mm, expected.water_bed_mm);
    EXPECT_EQ(chunk.water_depth_mm, expected.water_depth_mm);
    EXPECT_EQ(chunk.water_edge_flux, expected.water_edge_flux);
    EXPECT_EQ(chunk.water_level_data, expected.water_level_data);
    EXPECT_EQ(chunk.water_flow_data, expected.water_flow_data);
    EXPECT_EQ(chunk.water_sim_terrain_height, expected.water_sim_terrain_height);
    EXPECT_EQ(chunk.has_water_sim.load(), expected.has_water_sim.load());
    EXPECT_EQ(chunk.current_water_resolution.load(), expected.current_water_resolution.load());
    EXPECT_EQ(chunk.max_water_delta_last_tick, 0.0f);
}

void ExpectPersistedWaterAuthority(const fs::path& save_dir, const IVec3& coords) {
    using Luminumbra::Persistence::WorldSaveService;
    const auto persisted = WorldSaveService::read_chunk(save_dir, coords, true);
    ASSERT_EQ(persisted.status, WorldSaveService::ChunkReadStatus::Found) << persisted.error;
    ASSERT_TRUE(persisted.chunk);
    EXPECT_TRUE(persisted.chunk->has_water_authority());
}

TEST(WorldDurableResidency, FlagOffEvictionStillErases) {
    DurableFixture fx(/*durable=*/false);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    int modified = 0;
    const auto edited = fx.EditAtSpawnAndFindEdited(&modified);
    ASSERT_GT(modified, 0);
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();

    fx.Settle(fx.FarAnchor(), kSettleIterations);
    EXPECT_FALSE(fx.world->find_streamed_chunk(coords));
    EXPECT_FALSE(fx.world->find_authoritative_chunk(coords));
    EXPECT_EQ(fx.world->parking_status().parked_count, 0u);
}

TEST(WorldDurableResidency, EditedChunkParksAndReturnsIdentically) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();
    const std::uint64_t recorded_hash = HashVec(edited->sdf_data);

    fx.world->note_persistence_tick(7);
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    EXPECT_FALSE(fx.world->find_streamed_chunk(coords));
    EXPECT_EQ(fx.world->find_authoritative_chunk(coords), edited);

    const auto status = fx.world->parking_status();
    EXPECT_GE(status.parked_count, 1u);
    EXPECT_GT(status.parked_bytes, 0u);
    EXPECT_EQ(status.oldest_parked_tick, 7);

    const auto parked_snapshot = fx.world->snapshot_parked_chunks();
    EXPECT_TRUE(Contains(parked_snapshot, edited.get()));
    for (const auto& parked : parked_snapshot) {
        ASSERT_TRUE(parked);
        EXPECT_TRUE(parked->needs_authority());
        EXPECT_FALSE(parked->has_collision.load());
        EXPECT_EQ(parked->current_lod.load(), -1);
    }

    fx.world->sync_water_authority();
    const auto water_inputs = fx.world->water_authority_input_items();
    edited->mark_water_state_dirty();
    ASSERT_TRUE(fx.world->unpark_chunk(edited->get_id()));
    fx.world->sync_water_authority();
    EXPECT_EQ(fx.world->water_authority_input_items() - water_inputs, 1u);
    EXPECT_TRUE(edited->has_water_authority());

    fx.Settle(fx.SpawnAnchor(), kReturnIterations);
    EXPECT_EQ(fx.world->find_streamed_chunk(coords), edited);
    EXPECT_FALSE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    EXPECT_EQ(HashVec(edited->sdf_data), recorded_hash);
}

TEST(WorldDurableResidency, WholeSnapshotCommitReleasesParkedPayloadAndReturnRestoresTruth) {
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);
    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_NE(edited, nullptr);
    const auto coords = edited->get_coords();
    const auto sdf_hash = HashVec(edited->sdf_data);
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    ASSERT_TRUE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    // Hash reads observe the last completed boundary; settle it as a finished tick would.
    fx.world->sync_water_authority();
    const auto before = fx.session->ComputeChunkStateHash();
    const auto parked_bytes = fx.world->parking_status().parked_bytes;
    const auto generation = fx.world->debug_dirty_generation();
    fx.world->release_clean_parked_chunks();
    EXPECT_EQ(fx.world->debug_dirty_generation(), generation);
    ASSERT_TRUE(fx.session->SaveWorldState());
    EXPECT_EQ(fx.world->debug_dirty_generation(), generation + 1);
    EXPECT_FALSE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    EXPECT_LT(fx.world->parking_status().parked_bytes, parked_bytes);
    EXPECT_EQ(fx.session->ComputeChunkStateHash(), before);
    EXPECT_FALSE(fx.world->find_streamed_chunk(coords));
    ASSERT_TRUE(fx.world->restore_authoritative_chunk(coords));
    const auto restored = fx.world->find_streamed_chunk(coords);
    ASSERT_NE(restored, nullptr);
    EXPECT_NE(restored, edited);
    EXPECT_EQ(HashVec(restored->sdf_data), sdf_hash);
    EXPECT_EQ(restored->sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
}

TEST(WorldDurableResidency, FailedWholeSaveRetainsDirtyParkedPayloadAndInventory) {
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);
    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_NE(edited, nullptr);
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    ASSERT_TRUE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    const auto inventory = fx.world->durable_chunk_inventory();
    Luminumbra::Persistence::WorldSaveService::set_before_active_regions_replace_for_testing(
        [] { return false; });
    const bool saved = fx.session->SaveWorldState();
    Luminumbra::Persistence::WorldSaveService::set_before_active_regions_replace_for_testing(
        nullptr);
    EXPECT_FALSE(saved);
    EXPECT_TRUE(edited->is_voxel_data_dirty());
    EXPECT_TRUE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    EXPECT_EQ(fx.world->durable_chunk_inventory(), inventory);
}

TEST(WorldDurableResidency, OnlyAuthoritativeChunksAreParked) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    // Water that moved makes a chunk authoritative; everything else is regenerable and erased.
    for (const auto& parked : fx.world->snapshot_parked_chunks()) {
        ASSERT_TRUE(parked);
        EXPECT_TRUE(parked->needs_authority());
    }
}

TEST(WorldDurableResidency, ByteLimitKeepsDirtyChunkResidentAndRequestsSave) {
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.world->set_parked_bytes_limit(1);
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();
    // Check every voxel-edited owner: snapshot order differs across standard libraries.
    auto edited_chunks = fx.world->snapshot_streamed_chunks();
    std::erase_if(edited_chunks, [](const auto& chunk) { return !chunk->has_terrain_authority(); });
    ASSERT_FALSE(edited_chunks.empty());
    ASSERT_TRUE(Contains(edited_chunks, edited.get()));

    fx.Settle(fx.FarAnchor(), kSettleIterations);
    EXPECT_TRUE(fx.world->find_streamed_chunk(coords));
    for (const auto& chunk : edited_chunks) {
        EXPECT_EQ(fx.world->find_streamed_chunk(chunk->get_coords()), chunk);
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
    }
    const auto status = fx.world->parking_status();
    EXPECT_EQ(status.parked_count, 0u);
    EXPECT_GE(status.blocked_dirty, 1u);
    EXPECT_TRUE(status.save_requested);
    EXPECT_TRUE(fx.world->persistence_save_requested());

    fx.world->clear_persistence_save_request();
    EXPECT_FALSE(fx.world->persistence_save_requested());

    // Deferred evictions must retry even when a successful save changes no suspension state
    // and has no parked payload to release.
    // Settle advances water too. Saved calm counters can dirty an edited owner again before
    // the next activation, so freeze simulation at the save boundary, as in the clean-owner test.
    auto* water = fx.session->GetWaterSystem();
    ASSERT_NE(water, nullptr);
    water->SetBootPaused(true);
    const auto generation = fx.world->debug_dirty_generation();
    ASSERT_TRUE(fx.session->SaveWorldState());
    EXPECT_EQ(fx.world->debug_dirty_generation(), generation);
    ASSERT_FALSE(edited->is_voxel_data_dirty());
    ASSERT_FALSE(edited->is_water_state_dirty());
    for (const auto& chunk : edited_chunks) {
        ASSERT_FALSE(chunk->is_voxel_data_dirty());
        ASSERT_FALSE(chunk->is_water_state_dirty());
    }
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    EXPECT_FALSE(fx.world->find_streamed_chunk(coords));
    EXPECT_FALSE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    for (const auto& chunk : edited_chunks) {
        EXPECT_FALSE(chunk->is_voxel_data_dirty());
        EXPECT_FALSE(chunk->is_water_state_dirty());
        EXPECT_FALSE(fx.world->find_streamed_chunk(chunk->get_coords()));
        EXPECT_FALSE(Contains(fx.world->snapshot_parked_chunks(), chunk.get()));
    }
}

using CoordKey = std::tuple<int, int, int>;

std::set<CoordKey> ResidentCoords(const SHIELD_WorldSystem& world) {
    std::set<CoordKey> keys;
    for (const auto& chunk : world.snapshot_streamed_chunks()) {
        if (chunk) {
            const IVec3 coords = chunk->get_coords();
            keys.emplace(coords.x, coords.y, coords.z);
        }
    }
    return keys;
}

// Resident chunks that cannot be regenerated: the ones the parking path must retain.
std::set<CoordKey> ResidentAuthorityCoords(const SHIELD_WorldSystem& world) {
    std::set<CoordKey> keys;
    for (const auto& chunk : world.snapshot_streamed_chunks()) {
        if (chunk && chunk->needs_authority()) {
            const IVec3 coords = chunk->get_coords();
            keys.emplace(coords.x, coords.y, coords.z);
        }
    }
    return keys;
}

struct UnsavedRefusalTrace {
    std::set<CoordKey> refused;
    std::set<CoordKey> resident_after_refusal;
    std::set<CoordKey> resident_after_exploration;
    std::set<CoordKey> resident_after_service;
    std::size_t blocked_after_refusal = 0;
    std::size_t parked_after_service = 0;

    bool operator==(const UnsavedRefusalTrace&) const = default;
};

// A clean chunk that holds authority but is absent from the durable inventory cannot be
// regenerated, so the parked limit refuses it. The host must still be asked for the save that
// makes it durable. Exploring on keeps the refused chunk and stays inside the residency bounds.
void RunUnsavedRefusal(UnsavedRefusalTrace& trace) {
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.world->set_parked_bytes_limit(1);
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();
    ASSERT_TRUE(fx.session->SaveWorldState());
    ASSERT_FALSE(edited->is_voxel_data_dirty());
    ASSERT_TRUE(edited->needs_authority());
    fx.world->forget_durable_chunks({coords});
    fx.world->clear_persistence_save_request();
    ASSERT_FALSE(fx.world->persistence_save_requested());

    fx.Settle(fx.FarAnchor(), kSettleIterations);
    ASSERT_EQ(fx.world->find_streamed_chunk(coords), edited);
    // Settling at the distant anchor also admits authority that is still dirty and requests its own
    // save. Commit everything, then leave only the clean chunk outside the durable inventory so
    // that nothing but its refusal can ask for the next save.
    // Frame-water bookkeeping can dirty the edited chunk again while exploring. Freeze it
    // before the save: forty streaming updates do not guarantee the 120 calm steps to sleep.
    auto* water = fx.session->GetWaterSystem();
    ASSERT_NE(water, nullptr);
    water->SetBootPaused(true);
    ASSERT_TRUE(fx.session->SaveWorldState());
    ASSERT_FALSE(edited->is_voxel_data_dirty());
    fx.world->forget_durable_chunks({coords});
    fx.world->clear_persistence_save_request();
    ASSERT_FALSE(fx.world->persistence_save_requested());
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    ASSERT_EQ(fx.world->find_streamed_chunk(coords), edited);
    ASSERT_FALSE(edited->is_voxel_data_dirty());
    trace.refused = ResidentAuthorityCoords(*fx.world);
    trace.resident_after_refusal = ResidentCoords(*fx.world);
    const auto refused = fx.world->parking_status();
    trace.blocked_after_refusal = refused.blocked_dirty;
    EXPECT_EQ(refused.parked_count, 0u);
    EXPECT_GE(refused.blocked_dirty, 1u);
    EXPECT_TRUE(refused.save_requested);
    EXPECT_TRUE(fx.world->persistence_save_requested());

    // Explore without servicing the request: refused chunks stay and the bounds hold.
    const float step = static_cast<float>(Luminumbra::CHUNK_SIZE_X);
    for (const float chunks : {2.0f * kFarChunks, 3.0f * kFarChunks}) {
        fx.Settle(fx.AnchorAt(fx.spawn.x + chunks * step, fx.spawn.z + chunks * step),
                  kSettleIterations);
        EXPECT_EQ(fx.world->find_streamed_chunk(coords), edited);
        EXPECT_LE(fx.world->snapshot_streamed_chunks().size(),
                  Luminumbra::World::kStreamingMaxActiveChunks);
        EXPECT_LE(fx.world->parking_status().parked_count, Luminumbra::World::kMaxParkedChunks);
        EXPECT_TRUE(fx.world->persistence_save_requested());
    }
    trace.resident_after_exploration = ResidentCoords(*fx.world);

    // The host services the request exactly as the server runner does, then the chunk drains.
    ASSERT_TRUE(fx.session->PersistenceSaveRequested());
    ASSERT_TRUE(fx.session->SaveWorldState());
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    EXPECT_FALSE(fx.world->find_streamed_chunk(coords));
    EXPECT_FALSE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    const auto inventory = fx.world->durable_chunk_inventory();
    EXPECT_NE(std::find(inventory.begin(), inventory.end(), coords), inventory.end());
    trace.resident_after_service = ResidentCoords(*fx.world);
    trace.parked_after_service = fx.world->parking_status().parked_count;
}

TEST(WorldDurableResidency, RefusedUnsavedAuthorityRequestsSaveAndDrains) {
    UnsavedRefusalTrace trace;
    RunUnsavedRefusal(trace);
    EXPECT_FALSE(trace.refused.empty());
    EXPECT_EQ(trace.parked_after_service, 0u);
}

TEST(WorldDurableResidency, RefusedUnsavedAuthorityDrainIsDeterministic) {
    UnsavedRefusalTrace first;
    UnsavedRefusalTrace second;
    RunUnsavedRefusal(first);
    RunUnsavedRefusal(second);
    EXPECT_EQ(first, second);
    EXPECT_FALSE(first.refused.empty());
}

TEST(WorldDurableResidency, ClientRefusalGatesDueAndPressureSaves) {
    EXPECT_FALSE(Luminumbra::Client::SaveSessionWhenDue(nullptr, true));
    for (const bool pressure : {false, true}) {
        SCOPED_TRACE(pressure);
        DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
        ASSERT_TRUE(fx.created) << fx.error;
        fx.Settle(fx.SpawnAnchor(), kSettleIterations);
        ASSERT_TRUE(fx.session->SaveWorld());
        if (!pressure) {
            std::ifstream input(fx.session->GetWorldSaveDir() / "world_info.json");
            auto metadata = nlohmann::json::parse(input);
            input.close();
            Luminumbra::world::WorldClock(9000).write_metadata(metadata);
            auto ledger = fx.session->GetActiveRegionLedger();
            ledger.restore_clock(Luminumbra::world::WorldClock(9000));
            ASSERT_TRUE(Luminumbra::Persistence::WorldSaveService::save_metadata_and_active_regions(
                metadata.dump(), ledger, fx.session->GetWorldSaveDir()));
            ASSERT_TRUE(fx.session->LoadWorldState());
            fx.Settle(fx.SpawnAnchor(), kSettleIterations);
        }
        const auto edited = fx.EditAtSpawnAndFindEdited();
        ASSERT_TRUE(edited);
        if (pressure) {
            fx.session->SetParkedBytesLimit(1);
            fx.Settle(fx.FarAnchor(), kSettleIterations);
            ASSERT_TRUE(fx.session->PersistenceSaveRequested());
        } else {
            ASSERT_TRUE(fx.session->PersistenceAutosaveDue());
        }
        const auto directory = fx.session->GetWorldSaveDir();
        const auto tree = [&] {
            std::map<fs::path, std::string> files;
            for (const auto& entry : fs::recursive_directory_iterator(directory)) {
                if (!entry.is_regular_file())
                    continue;
                std::ifstream input(entry.path(), std::ios::binary);
                std::ostringstream bytes;
                bytes << input.rdbuf();
                files.emplace(entry.path().lexically_relative(directory), bytes.str());
            }
            return files;
        };
        const auto committed = tree();
        const auto revision = edited->voxel_revision();
        // Entry refusal, digest refusal, and resolved-content refusal use this exact client gate.
        for (int refusal = 0; refusal < 3; ++refusal) {
            SCOPED_TRACE(refusal);
            const bool allowed = Luminumbra::Client::SessionPersistenceAllowed(
                true, refusal == 0 ? 2 : 0, refusal == 1, refusal == 2);
            ASSERT_FALSE(allowed);
            EXPECT_FALSE(Luminumbra::Client::SaveSessionWhenDue(fx.session.get(), allowed));
            EXPECT_EQ(tree(), committed);
            EXPECT_TRUE(edited->is_voxel_data_dirty());
            EXPECT_EQ(edited->voxel_revision(), revision);
            if (pressure) {
                EXPECT_TRUE(fx.session->PersistenceSaveRequested());
            } else {
                EXPECT_TRUE(fx.session->PersistenceAutosaveDue());
            }
        }
        EXPECT_TRUE(Luminumbra::Client::SaveSessionWhenDue(fx.session.get(), true));
        EXPECT_NE(tree(), committed);
        EXPECT_FALSE(edited->is_voxel_data_dirty());
        EXPECT_FALSE(fx.session->PersistenceSaveRequested());
        EXPECT_FALSE(fx.session->PersistenceAutosaveDue());
        const auto saved = tree();
        EXPECT_FALSE(Luminumbra::Client::SaveSessionWhenDue(fx.session.get(), true));
        EXPECT_EQ(tree(), saved);
    }
}

TEST(WorldDurableResidency, RegionDigestWorkIsLinearAndPublicationInvalidatesAdmission) {
    namespace P = Luminumbra::Persistence;
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    constexpr int regions = 64;
    for (int region = 0; region < regions; ++region) {
        auto chunk = std::make_shared<Chunk>(IVec3(region * 32, 0, 0));
        chunk->set_state(ChunkState::Idle);
        chunk->heightmap_data = {static_cast<float>(region)};
        chunk->mark_voxel_data_dirty();
        ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
    }
    ASSERT_EQ(fx.world->authority_region_keys().size(), regions);
    const P::RegionDigestInputs complete{fx.world->snapshot_streamed_chunks(),
                                         fx.world->snapshot_parked_chunks(),
                                         fx.world->durable_chunk_inventory()};
    const auto before = fx.world->region_digest_input_items();
    P::RegionDigestOperation operation(fx.session->GetWorldSaveDir(), true);
    for (int region = 0; region < regions; ++region) {
        const Luminumbra::world::RegionKey key{region, 0};
        const auto grouped = fx.world->region_digest_inputs(region, 0);
        ASSERT_EQ(grouped.live.size(), 1u);
        EXPECT_EQ(operation.digest(key, grouped),
                  P::WorldSaveService::region_simulation_digest(
                      fx.session->GetWorldSaveDir(), key, complete));
    }
    EXPECT_EQ(fx.world->region_digest_input_items() - before, regions);
    EXPECT_EQ(operation.input_items(), regions);
    EXPECT_EQ(operation.index_reads(), 1u);
    const auto grouped = fx.world->region_digest_inputs(0, 0);
    const auto expected = operation.digest({0, 0}, grouped);
    ASSERT_TRUE(fx.session->SaveWorldState());
    EXPECT_EQ(operation.digest({0, 0}, grouped), expected);
    EXPECT_EQ(operation.index_reads(), 2u);
    {
        std::ofstream payload(
            P::WorldSaveService::region_file_path(fx.session->GetWorldSaveDir(), 0, 0),
            std::ios::binary | std::ios::trunc);
        payload << "damaged actual member";
        ASSERT_TRUE(payload.good());
    }
    EXPECT_THROW((void)operation.digest({0, 0}, grouped), std::runtime_error);
}

TEST(WorldDurableResidency, GenerationAndTerrainPreparationRegisterLiveDigestAuthority) {
    namespace P = Luminumbra::Persistence;
    for (const int insertion : {0, 1, 2}) {
        SCOPED_TRACE(insertion);
        DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
        ASSERT_TRUE(fx.created) << fx.error;
        const IVec3 coords(128, 0, 128);
        if (insertion == 2) {
            ASSERT_TRUE(fx.world->PrepareTerrainVoxelEdit(Vec3(2056, 8, 2056), 1.0f));
        } else {
            if (insertion == 1) {
                const auto placeholder = std::make_shared<Chunk>(coords);
                ASSERT_TRUE(fx.world->adopt_streamed_chunk(placeholder));
            }
            fx.world->dispatch_generation_jobs(std::vector<IVec3>{coords});
            fx.world->wait_for_streaming_jobs();
        }
        const auto chunk = fx.world->find_streamed_chunk(coords);
        ASSERT_TRUE(chunk);
        ASSERT_FALSE(chunk->sdf_data.empty());
        auto grouped = fx.world->region_digest_inputs(4, 4);
        ASSERT_EQ(grouped.live.size(), 1u);
        EXPECT_EQ(grouped.live.front(), chunk);
        const auto compare_digest = [&] {
            const P::RegionDigestInputs complete{fx.world->snapshot_streamed_chunks(),
                                                 fx.world->snapshot_parked_chunks(),
                                                 fx.world->durable_chunk_inventory()};
            grouped = fx.world->region_digest_inputs(4, 4);
            const auto digest = P::WorldSaveService::region_simulation_digest(
                fx.session->GetWorldSaveDir(), {4, 4}, grouped);
            EXPECT_EQ(digest,
                      P::WorldSaveService::region_simulation_digest(
                          fx.session->GetWorldSaveDir(), {4, 4}, complete));
            return digest;
        };
        chunk->sdf_data.front() = -3.0f;
        chunk->mark_voxel_data_dirty();
        const auto edited = compare_digest();
        ASSERT_TRUE(fx.session->SaveWorldState());
        EXPECT_EQ(compare_digest(), edited);
        chunk->sdf_data.front() = -7.0f;
        chunk->mark_voxel_data_dirty();
        EXPECT_NE(compare_digest(), edited);
        // Water changes on a previously saved generated chunk also override durable bytes.
        const auto terrain_digest = compare_digest();
        chunk->water_depth_mm = {3000};
        chunk->mark_water_state_dirty();
        EXPECT_NE(compare_digest(), terrain_digest);
        fx.world->clear_world(fx.physics);
        EXPECT_TRUE(fx.world->region_digest_inputs(4, 4).live.empty());
        EXPECT_FALSE(fx.world->has_region_members(4, 4));
    }
}

TEST(WorldDurableResidency, RegionDigestExcludesWaterMirrorsAndDirtyBookkeeping) {
    namespace P = Luminumbra::Persistence;
    auto chunk = std::make_shared<Chunk>(IVec3{});
    chunk->set_state(ChunkState::Idle);
    chunk->sdf_data.assign(17u * 17u * 17u, -1.0f);
    chunk->water_depth_mm = {1000};
    chunk->mark_voxel_data_dirty();
    const P::RegionDigestInputs inputs{{chunk}, {}, {}};
    const auto digest = P::WorldSaveService::region_simulation_digest({}, {0, 0}, inputs);
    chunk->water_level_data = {3.0f};
    chunk->mark_water_state_dirty();
    EXPECT_EQ(P::WorldSaveService::region_simulation_digest({}, {0, 0}, inputs), digest);
    chunk->clear_voxel_data_dirty();
    chunk->clear_water_state_dirty();
    EXPECT_EQ(P::WorldSaveService::region_simulation_digest({}, {0, 0}, inputs), digest);
    chunk->water_depth_mm.front() += 1;
    EXPECT_NE(P::WorldSaveService::region_simulation_digest({}, {0, 0}, inputs), digest);
}

std::shared_ptr<Chunk> FlowingRegionChunk(const IVec3& coords) {
    auto chunk = std::make_shared<Chunk>(coords);
    chunk->set_state(ChunkState::Idle);
    // Fixed fixture bounds: a 17^3 terrain lattice and a 16^2 water grid.
    chunk->sdf_data.assign(std::size_t{17} * 17 * 17, 1.0f);
    chunk->heightmap_data.assign(std::size_t{17} * 17, 0.0f);
    chunk->material_data.assign(std::size_t{17} * 17 * 17, 2);
    constexpr std::size_t cells = std::size_t{16} * 16;
    chunk->has_water_sim.store(true);
    chunk->current_water_resolution.store(16);
    chunk->water_depth_mm.assign(cells, 1000);
    chunk->water_depth_mm[15] = 4000;
    chunk->water_bed_mm.assign(cells, 0);
    chunk->water_edge_flux.assign(2 * cells, 7);
    chunk->water_level_data.assign(cells, 1.0f);
    chunk->water_flow_data.assign(cells, Luminumbra::Vec2(0.0f));
    chunk->water_sim_terrain_height.assign(cells, 0.0f);
    chunk->water_rest_level.assign(cells, 0.0f);
    chunk->is_water_sleeping.store(false);
    chunk->max_water_delta_last_tick = 0.25f;
    chunk->ticks_below_threshold = 2;
    chunk->mark_voxel_data_dirty();
    return chunk;
}

TEST(ActiveRegions, IncrementalRegionDigestPreservesCanonicalJsonBytes) {
    namespace P = Luminumbra::Persistence;
    Luminumbra::WorldStreamingState state;
    const auto verify = [&state] {
        const auto snapshot =
            nlohmann::json::parse(P::SerializeWorldStreamingStateSnapshotJson(state));
        auto contents = nlohmann::json::array();
        for (const auto& chunk : snapshot.at("chunks")) {
            nlohmann::json content;
            for (const auto* field : {"chunk_id",
                                      "coords",
                                      "sdf_data",
                                      "heightmap_data",
                                      "material_data",
                                      "water_depth_mm",
                                      "water_bed_mm",
                                      "water_edge_flux",
                                      "has_water_sim",
                                      "current_water_resolution",
                                      "is_water_sleeping",
                                      "max_water_delta_last_tick",
                                      "ticks_below_threshold"})
                content[field] = chunk.at(field);
            contents.push_back(std::move(content));
        }
        const nlohmann::json canonical = {{"hash_scope", "region_content_v2"},
                                          {"chunks", contents}};
        EXPECT_EQ(P::ComputeRegionContentHash(state), P::StableChecksum(canonical.dump(4) + "\n"));
    };
    verify();
    state.insert_chunk(FlowingRegionChunk({32, 0, 0}));
    verify();
    state.insert_chunk(FlowingRegionChunk({31, 0, 0}));
    verify();
}

TEST(WorldDurableResidency, EvictionSnapshotExcludesWorkerStagingAndPreservesAuthority) {
    namespace P = Luminumbra::Persistence;
    auto chunk = FlowingRegionChunk({0, 0, 0});
    chunk->pending_mesh_indices = {0, 1, 2};
    chunk->pending_water_mesh_indices = {2, 1, 0};
    Luminumbra::WorldStreamingState state;
    state.insert_chunk(chunk);
    const auto full = nlohmann::json::parse(P::SerializeWorldStreamingStateSnapshotJson(state));
    const auto authority = nlohmann::json::parse(P::SerializeChunkAuthoritySnapshotJson(*chunk));
    EXPECT_FALSE(full.at("chunks").at(0).at("pending_mesh_indices").empty());
    EXPECT_TRUE(authority.at("chunks").at(0).at("pending_mesh_indices").empty());
    EXPECT_TRUE(authority.at("chunks").at(0).at("pending_water_mesh_indices").empty());
    Luminumbra::WorldStreamingState loaded;
    std::vector<std::string> errors;
    ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(authority.dump(), loaded, errors));
    const auto restored = loaded.find_chunk(chunk->get_id());
    ASSERT_NE(restored, nullptr);
    // This one-region fixture uses the complete terrain/water authority projection.
    EXPECT_EQ(P::ComputeRegionContentHash(state), P::ComputeRegionContentHash(loaded));
}

TEST(WorldDurableResidency, GeneratedWaterAuthoritySurvivesLodPromotionAndPersistence) {
    namespace P = Luminumbra::Persistence;
    const auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    chunk->set_state(ChunkState::Ready);
    chunk->heightmap_data.assign(17u * 17u, 8.0f);
    chunk->water_depth_mm = {12};
    chunk->water_bed_mm = {8000};
    chunk->water_edge_flux = {0, 0};
    chunk->mark_sdf_generated_current_params();
    chunk->set_water_authority();
    chunk->clear_voxel_data_dirty();
    Luminumbra::WorldStreamingState state;
    state.insert_chunk(chunk);
    const auto hash = P::ComputeRegionContentHash(state);
    const auto revision = chunk->voxel_revision();
    chunk->sdf_data.assign(17u * 17u * 17u, 3.0f);
    chunk->material_data.assign(17u * 17u * 17u, 1u);
    chunk->mark_sdf_generated_current_params();
    chunk->clear_voxel_data_dirty_after_generation();
    EXPECT_GT(chunk->voxel_revision(), revision);
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
    EXPECT_FALSE(chunk->has_terrain_authority());
    EXPECT_EQ(P::ComputeRegionContentHash(state), hash);
    auto bytes = P::SerializeWorldStreamingStateSnapshotJson(state);
    Luminumbra::WorldStreamingState loaded;
    std::vector<std::string> errors;
    ASSERT_TRUE(P::LoadWorldStreamingStateSnapshotJson(bytes, loaded, errors));
    EXPECT_EQ(P::ComputeRegionContentHash(loaded), hash);
    const auto restored = loaded.snapshot_chunks().front();
    EXPECT_TRUE(restored->has_water_authority());
    EXPECT_FALSE(restored->has_terrain_authority());
    restored->sdf_data.front() = -2.0f;
    restored->mark_voxel_data_dirty();
    EXPECT_NE(P::ComputeRegionContentHash(loaded), hash);
    auto invalid = nlohmann::json::parse(bytes);
    invalid["chunks"][0]["water_state"]["terrain_authoritative"] = "unknown";
    EXPECT_FALSE(P::LoadWorldStreamingStateSnapshotJson(invalid.dump(), loaded, errors));
}

TEST(WorldDurableResidency, FlagOffMembershipIsInertAndEnablingInventoriesExistingChunksOnce) {
    DurableFixture fx(/*durable=*/false);
    ASSERT_TRUE(fx.created) << fx.error;
    const auto before = fx.world->region_digest_membership_updates();
    const auto chunk = std::make_shared<Chunk>(IVec3(128, 0, 128));
    chunk->set_state(ChunkState::Ready);
    chunk->heightmap_data = {3.0f};
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
    EXPECT_EQ(fx.world->region_digest_membership_updates(), before);
    fx.world->set_durable_residency(true);
    EXPECT_EQ(fx.world->region_digest_inputs(4, 4).live, std::vector{chunk});
    const auto enabled = fx.world->region_digest_membership_updates();
    fx.world->set_durable_residency(true);
    EXPECT_EQ(fx.world->region_digest_membership_updates(), enabled);
    fx.world->remember_durable_chunks({chunk->get_coords()});
    const auto remembered = fx.world->region_digest_membership_updates();
    fx.world->remember_durable_chunks({chunk->get_coords()});
    EXPECT_EQ(fx.world->region_digest_membership_updates(), remembered);
    fx.world->set_durable_residency(false);
    EXPECT_TRUE(fx.world->region_digest_inputs(4, 4).live.empty());
}

TEST(WorldDurableResidency, DurableSchedulerPrefixRespectsZeroAndPartialHeadroom) {
    for (const std::size_t headroom : {0u, 1u}) {
        SCOPED_TRACE(headroom);
        DurableFixture fx(/*durable=*/true);
        ASSERT_TRUE(fx.created) << fx.error;
        fx.world->clear_world(fx.physics);
        constexpr std::size_t cap = 8192; // Shipping resident admission limit.
        ASSERT_GT(cap, headroom);
        for (std::size_t i = 0; i < cap - headroom; ++i) {
            const auto chunk = std::make_shared<Chunk>(IVec3(1000 + static_cast<int>(i), 0, 0));
            // Loading placeholders do not schedule meshes or colliders in this admission test.
            chunk->set_state(ChunkState::Loading);
            ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
        }
        std::vector<IVec3> durable;
        for (int z = -16; z <= 16; ++z)
            for (int x = -16; x <= 16; ++x)
                for (int y = -16; y <= 16; ++y)
                    durable.emplace_back(x, y, z);
        fx.world->remember_durable_chunks(durable);
        std::size_t loads = 0;
        fx.world->set_durable_chunk_loader(
            [&](const IVec3& coords) {
                ++loads;
                const auto chunk = std::make_shared<Chunk>(coords);
                chunk->heightmap_data = {8.0f};
                chunk->mark_sdf_loaded_or_edited();
                return chunk;
            },
            [](const std::string&) { ADD_FAILURE() << "unexpected durable read failure"; });
        fx.world->update(fx.session->GetRegistry(), {Vec3(0, 8, 0)}, nullptr);
        // Durable admission is measured on update 1, before generation or eviction.
        const auto& stats = fx.world->get_last_streaming_budget_stats();
        ASSERT_GT(static_cast<std::size_t>(stats.generation_budget), headroom);
        ASSERT_GT(stats.generation_candidates, headroom);
        EXPECT_EQ(loads, headroom);
        EXPECT_EQ(stats.scheduled_generation, headroom);
        EXPECT_EQ(stats.unloaded_chunks, 0u);
        EXPECT_LE(stats.active_chunks_after, cap);
    }
}

TEST(WorldDurableResidency, DurableRestorationReplacesOnlyEmptyPlaceholders) {
    for (const bool populated : {false, true}) {
        SCOPED_TRACE(populated);
        DurableFixture fx(/*durable=*/true);
        ASSERT_TRUE(fx.created) << fx.error;
        const IVec3 coords(128, 0, 128);
        const auto resident = std::make_shared<Chunk>(coords);
        if (populated)
            resident->heightmap_data = {7.0f};
        ASSERT_TRUE(fx.world->adopt_streamed_chunk(resident));
        const auto saved = std::make_shared<Chunk>(coords);
        saved->sdf_data.assign(17u * 17u * 17u, -3.0f);
        saved->mark_sdf_loaded_or_edited();
        int loads = 0;
        fx.world->set_durable_chunk_loader(
            [&](const IVec3& requested) {
                EXPECT_EQ(requested, coords);
                ++loads;
                return saved;
            },
            [](const std::string&) { ADD_FAILURE() << "unexpected durable read failure"; });
        fx.world->remember_durable_chunks({coords});
        ASSERT_TRUE(fx.world->restore_authoritative_chunk(coords));
        EXPECT_EQ(loads, populated ? 0 : 1);
        EXPECT_EQ(fx.world->find_streamed_chunk(coords), populated ? resident : saved);
        const auto grouped = fx.world->region_digest_inputs(4, 4);
        ASSERT_EQ(grouped.live.size(), 1u);
        EXPECT_EQ(grouped.live.front(), populated ? resident : saved);
    }
}

TEST(WorldDurableResidency, InvalidDurableRestorationPreservesPlaceholderAndStopsGeneration) {
    for (const int failure : {0, 1, 2, 3}) {
        SCOPED_TRACE(failure);
        DurableFixture fx(/*durable=*/true);
        ASSERT_TRUE(fx.created) << fx.error;
        const IVec3 coords(128, 0, 128);
        const auto placeholder = std::make_shared<Chunk>(coords);
        ASSERT_TRUE(fx.world->adopt_streamed_chunk(placeholder));
        int faults = 0;
        fx.world->set_durable_chunk_loader(
            [&](const IVec3&) -> std::shared_ptr<Chunk> {
                if (failure == 0)
                    return nullptr;
                if (failure == 1)
                    throw std::runtime_error("unreadable durable payload");
                const auto saved =
                    std::make_shared<Chunk>(failure == 2 ? IVec3(129, 0, 128) : coords);
                if (failure == 2)
                    saved->heightmap_data = {7.0f};
                return saved;
            },
            [&](const std::string&) { ++faults; });
        fx.world->remember_durable_chunks({coords});
        EXPECT_TRUE(fx.world->restore_authoritative_chunk(coords));
        EXPECT_EQ(faults, 1);
        EXPECT_EQ(fx.world->find_streamed_chunk(coords), placeholder);
        fx.world->dispatch_generation_jobs(std::vector<IVec3>{coords});
        fx.world->wait_for_streaming_jobs();
        EXPECT_EQ(fx.world->find_streamed_chunk(coords), placeholder);
        EXPECT_TRUE(placeholder->sdf_data.empty());
        EXPECT_EQ(faults, 1);
    }
}

TEST(WorldDurableResidency, EmptyCommittedLookupRefusesAuthority) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    const IVec3 coords(128, 0, 128);
    int loads = 0;
    int faults = 0;
    fx.world->set_durable_chunk_loader(
        [&](const IVec3& requested) {
            ++loads;
            return std::make_shared<Chunk>(requested);
        },
        [&](const std::string&) { ++faults; });
    EXPECT_EQ(fx.world->find_authoritative_chunk(coords), nullptr);
    EXPECT_EQ(loads, 0);
    fx.world->remember_durable_chunks({coords});
    EXPECT_EQ(fx.world->find_authoritative_chunk(coords), nullptr);
    EXPECT_EQ(loads, 1);
    EXPECT_EQ(faults, 1);
    EXPECT_TRUE(fx.world->restore_authoritative_chunk(coords));
    EXPECT_EQ(loads, 1);
    EXPECT_EQ(fx.world->find_streamed_chunk(coords), nullptr);
}

TEST(WorldDurableResidency, GroundObjectsReadSavedTerrainOnce) {
    using Status = Luminumbra::world::SimulationTerrain::Status;
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    const IVec3 coords(128, 0, 128);
    int loads = 0;
    float surface = 5.0f;
    const auto loader = [&](const IVec3& requested) {
        ++loads;
        auto saved = std::make_shared<Chunk>(requested);
        for (int z = 0; z < 17; ++z)
            for (int y = 0; y < 17; ++y)
                for (int x = 0; x < 17; ++x)
                    saved->sdf_data.push_back(static_cast<float>(y) - surface);
        saved->mark_sdf_loaded_or_edited();
        return saved;
    };
    fx.world->set_durable_chunk_loader(loader, [](const std::string& why) { FAIL() << why; });
    // An object that falls from the top of the chunk, over lower generated ground.
    const auto ground = [&](std::int64_t offset) {
        const auto corner = std::int64_t{128} * 16 * 1000;
        const auto hit =
            fx.world->ground_object_surface(corner + offset, 15000, corner + offset, -1000.0);
        EXPECT_EQ(hit.status, Status::Surface);
        return hit.y_mm;
    };
    fx.world->remember_durable_chunks({coords});
    for (int tick = 0; tick < 20; ++tick)
        EXPECT_EQ(ground(4000 + tick * 100), 5000);
    EXPECT_EQ(loads, 1);

    // A new save, a new loader and a forgotten record each end what was held.
    surface = 9.0f;
    fx.world->remember_durable_chunks({coords});
    EXPECT_EQ(ground(4000), 9000);
    EXPECT_EQ(ground(4100), 9000);
    EXPECT_EQ(loads, 2);
    surface = 3.0f;
    fx.world->set_durable_chunk_loader(loader, [](const std::string& why) { FAIL() << why; });
    EXPECT_EQ(ground(4000), 3000);
    EXPECT_EQ(loads, 3);
    fx.world->forget_durable_chunks({coords});
    EXPECT_EQ(ground(4000), -1000);
    EXPECT_EQ(loads, 3);
}

TEST(WorldDurableResidency, UnreadableRemeshNeighbourRefusesEditBeforeSdfChange) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    const IVec3 coords(128, 0, 128);
    const auto target = std::make_shared<Chunk>(coords);
    target->set_state(ChunkState::Ready);
    target->sdf_data.assign(std::size_t{17} * 17 * 17, -3.0f);
    target->mark_sdf_loaded_or_edited();
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(target));
    const auto sdf_before = target->sdf_data;
    const auto revision_before = target->voxel_revision();
    // A 2 m edit at the chunk centre touches only the target; the remesh band spans two
    // columns on each side, so every durable member below lies outside the edit sphere.
    std::vector<IVec3> neighbours;
    for (int y = -512; y <= 512; ++y)
        neighbours.emplace_back(coords.x + 2, y, coords.z);
    fx.world->remember_durable_chunks(neighbours);
    int loads = 0;
    int faults = 0;
    fx.world->set_durable_chunk_loader(
        [&](const IVec3& requested) -> std::shared_ptr<Chunk> {
            EXPECT_EQ(requested.x, coords.x + 2);
            ++loads;
            throw std::runtime_error("unreadable durable payload");
        },
        [&](const std::string&) { ++faults; });
    const Vec3 centre(static_cast<float>(coords.x * Luminumbra::CHUNK_SIZE_X) + 8.0f,
                      static_cast<float>(coords.y * Luminumbra::CHUNK_SIZE_Y) + 8.0f,
                      static_cast<float>(coords.z * Luminumbra::CHUNK_SIZE_Z) + 8.0f);
    EXPECT_EQ(fx.world->EditTerrainVoxel(centre, 2.0f, false, fx.physics), 0);
    EXPECT_EQ(loads, 1);
    EXPECT_EQ(faults, 1);
    EXPECT_EQ(target->sdf_data, sdf_before);
    EXPECT_EQ(target->voxel_revision(), revision_before);
    EXPECT_FALSE(target->is_voxel_data_dirty());
    EXPECT_EQ(fx.world->find_streamed_chunk(coords), target);
}

TEST(WorldDurableResidency, EditOfParkedChunkUnparksIt) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();

    fx.Settle(fx.FarAnchor(), kSettleIterations);
    ASSERT_TRUE(fx.world->find_authoritative_chunk(coords));
    ASSERT_FALSE(fx.world->find_streamed_chunk(coords));
    ASSERT_GE(fx.world->parking_status().parked_count, 1u);

    const float cs_x = static_cast<float>(Luminumbra::CHUNK_SIZE_X);
    const float cs_y = static_cast<float>(Luminumbra::CHUNK_SIZE_Y);
    const float cs_z = static_cast<float>(Luminumbra::CHUNK_SIZE_Z);
    const Vec3 center(static_cast<float>(coords.x) * cs_x + 8.0f,
                      static_cast<float>(coords.y) * cs_y + 8.0f,
                      static_cast<float>(coords.z) * cs_z + 8.0f);
    // Whether or not this edit changes voxels, touching a parked chunk unparks it.
    static_cast<void>(fx.world->EditTerrainVoxel(center, 2.0f, false, fx.physics));

    EXPECT_TRUE(fx.world->find_streamed_chunk(coords));
    EXPECT_FALSE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
}

TEST(WorldDurableResidency, AdoptReplacesParkedEntry) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();

    fx.Settle(fx.FarAnchor(), kSettleIterations);
    const auto parked = fx.world->find_authoritative_chunk(coords);
    ASSERT_TRUE(parked);
    ASSERT_FALSE(fx.world->find_streamed_chunk(coords));
    const std::size_t before = fx.world->parking_status().parked_count;
    ASSERT_GE(before, 1u);

    auto fresh = std::make_shared<Chunk>(coords);
    fresh->set_state(ChunkState::Idle);
    fresh->sdf_data = parked->sdf_data;

    EXPECT_TRUE(fx.world->adopt_streamed_chunk(fresh));
    EXPECT_EQ(fx.world->parking_status().parked_count, before - 1);
    EXPECT_EQ(fx.world->find_authoritative_chunk(coords), fresh);
}

TEST(WorldDurableResidency, ParkedChunksAppearOnceInAuthoritativeSnapshot) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);

    fx.Settle(fx.FarAnchor(), kSettleIterations);
    const auto snapshot = fx.world->snapshot_authoritative_chunks();

    using IdT = decltype(std::declval<const Chunk&>().get_id());
    std::set<const Chunk*> pointers;
    std::set<IdT> ids;
    std::size_t entries = 0;
    for (const auto& chunk : snapshot) {
        ASSERT_TRUE(chunk);
        ++entries;
        pointers.insert(chunk.get());
        ids.insert(chunk->get_id());
    }
    EXPECT_EQ(pointers.size(), entries) << "duplicate chunk pointer in authoritative snapshot";
    EXPECT_EQ(ids.size(), entries) << "duplicate chunk id in authoritative snapshot";
    EXPECT_TRUE(Contains(snapshot, edited.get()));
}

TEST(WorldDurableResidency, SyncWaterAuthorityPromotesWaterDirtyChunk) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    std::shared_ptr<Chunk> generated;
    for (const auto& chunk : fx.world->snapshot_streamed_chunks()) {
        if (chunk && chunk->sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
            !chunk->needs_authority()) {
            generated = chunk;
            break;
        }
    }
    ASSERT_TRUE(generated);

    generated->mark_water_state_dirty();
    EXPECT_TRUE(generated->needs_authority());
    EXPECT_GE(generated->water_revision(), 1u);

    fx.world->sync_water_authority();
    EXPECT_EQ(generated->sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
    EXPECT_TRUE(generated->has_water_authority());
    EXPECT_TRUE(generated->is_voxel_data_dirty());
    EXPECT_FALSE(generated->is_water_state_dirty());
    EXPECT_TRUE(generated->needs_authority());

    generated->mark_sdf_generated_current_params();
    EXPECT_EQ(generated->sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
    EXPECT_GE(generated->voxel_revision(), 1u);
    // A backfill must not acknowledge the unsaved water obligation carried by the dirty bit.
    generated->clear_voxel_data_dirty_after_generation();
    EXPECT_TRUE(generated->is_voxel_data_dirty());
}

TEST(WorldDurableResidency, WaterAuthoritySynchronizationVisitsOnlyDirtyInputs) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.world->sync_water_authority();
    const auto before = fx.world->water_authority_input_items();
    const auto chunk = std::make_shared<Chunk>(IVec3(128, 0, 128));
    chunk->heightmap_data = {3.0f};
    chunk->mark_water_state_dirty(); // A pre-adoption mutation must also be enrolled.
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
    for (int i = 0; i < 100; ++i)
        chunk->mark_water_state_dirty();
    fx.world->sync_water_authority();
    EXPECT_EQ(fx.world->water_authority_input_items() - before, 1u);
    EXPECT_TRUE(chunk->has_water_authority());
    EXPECT_FALSE(chunk->is_water_state_dirty());
    fx.world->sync_water_authority();
    EXPECT_EQ(fx.world->water_authority_input_items() - before, 1u);
    fx.world->clear_world(fx.physics);
    chunk->mark_water_state_dirty(); // Detached chunks cannot enqueue work in the old world.
    fx.world->sync_water_authority();
    EXPECT_EQ(fx.world->water_authority_input_items() - before, 1u);
}

TEST(WorldDurableResidency, ChunkNormalizeForParkDropsRenderBuffers) {
    Chunk chunk(IVec3(0, 0, 0));
    chunk.mesh_vertices.push_back(Luminumbra::VoxelVertex{});
    chunk.mesh_indices.push_back(0u);
    chunk.has_collision.store(true);
    chunk.current_lod.store(2);
    chunk.sdf_data.assign(10, 1.0f);

    chunk.normalize_for_park();

    EXPECT_TRUE(chunk.mesh_vertices.empty());
    EXPECT_EQ(chunk.mesh_vertices.capacity(), 0u);
    EXPECT_FALSE(chunk.has_collision.load());
    EXPECT_EQ(chunk.current_lod.load(), -1);
    EXPECT_EQ(chunk.get_state(), ChunkState::Idle);
    EXPECT_EQ(chunk.sdf_data.size(), 10u);
    EXPECT_GE(chunk.estimated_sim_bytes(), 10 * sizeof(float));
    EXPECT_GE(chunk.estimated_heap_bytes(), chunk.estimated_sim_bytes());
}

TEST(WorldDurableResidency, ChunkWaterRevisionMonotonic) {
    Chunk chunk(IVec3(0, 0, 0));
    chunk.mark_water_state_dirty();
    chunk.mark_water_state_dirty();
    EXPECT_EQ(chunk.water_revision(), 2u);

    chunk.clear_water_state_dirty();
    EXPECT_EQ(chunk.water_revision(), 2u);
    EXPECT_FALSE(chunk.is_water_state_dirty());
}

namespace Far = Luminumbra::World;
namespace Save = Luminumbra::Persistence;

Luminumbra::World::FarWorldAuthorityConfig SavedCaptureConfig() {
    auto limits = Luminumbra::Rendering::FarWorldSessionLimits(
        [](const void*) noexcept -> std::uint64_t { return 0; });
    limits.source.memory = std::make_shared<Far::FarVolumeMemoryPool>(256u * 1024u * 1024u);
    return {limits.source, limits.capture};
}

void CaptureSavedWindow(GameSession& session, Save::WorldSaveService::AuthorityWindow window) {
    std::string error;
    ASSERT_TRUE(session.EnableFarWorldAuthorityProducer(SavedCaptureConfig(), error)) << error;
    const auto binding = session.AcquireFarWorldCaptureBinding();
    ASSERT_TRUE(binding.current());
    ASSERT_TRUE(binding.producer->request_capture({&window, 1}));
    ASSERT_TRUE(session.PumpFarWorldAuthorityCapture());
    ASSERT_TRUE(session.PumpFarWorldAuthorityCapture());
    ASSERT_TRUE(binding.producer->capture_status().latest_ready)
        << binding.producer->capture_read_error();
    ASSERT_NE(binding.producer->capture(), nullptr);
}

constexpr std::size_t kLatticeSamples = 17u * 17u * 17u;

TEST(FarSavedWorld, PristineFirstSnapshotDoesNotExhaustCommittedAcquisition) {
    DurableFixture fx(true, true);
    ASSERT_TRUE(fx.created) << fx.error;
    const auto initial = fx.world->GetInitialChunkLoadList(fx.spawn);
    ASSERT_GE(initial.size(), 1875u);
    const auto edited = initial.front();
    for (const auto& coords : initial) {
        auto chunk = std::make_shared<Chunk>(coords);
        chunk->set_state(ChunkState::Idle);
        chunk->sdf_data.assign(kLatticeSamples, 1.0f);
        chunk->mark_sdf_generated_current_params();
        if (coords == edited) {
            chunk->sdf_data.front() = -3.0f;
            chunk->mark_voxel_data_dirty();
        }
        ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
    }
    ASSERT_TRUE(fx.session->SaveWorldStateTo(fx.session->GetWorldSaveDir(), nullptr, true));
    const auto id = fx.session->GetMetadata().worldId;
    // Separate the authority record budget from the bounded header scan.
    auto limits = SavedCaptureConfig().capture.read;
    limits.records = 1;
    limits.headers = 8192;
    limits.compressed_member_bytes = 64u * 1024u * 1024u;
    limits.decoded_member_bytes = 128u * 1024u * 1024u;
    Save::WorldSaveService::AuthorityWindowReader reader;
    std::string error;
    ASSERT_TRUE(reader.admit(fx.session->GetWorldSaveDir(), limits, error)) << error;
    const Save::WorldSaveService::AuthorityWindow window{
        edited.x - 24, edited.x + 24, edited.z - 24, edited.z + 24};
    const auto result = reader.read(window, limits);
    EXPECT_EQ(result.membership, Save::WorldSaveService::AuthorityMembership::Present)
        << result.error;
    EXPECT_EQ(result.chunks.size(), 1u);
    limits.headers = 1024;
    EXPECT_EQ(reader.read(window, limits).membership,
              Save::WorldSaveService::AuthorityMembership::Unavailable);
    for (const bool reopen : {false, true}) {
        SCOPED_TRACE(reopen);
        if (reopen) {
            ASSERT_TRUE(fx.session->LoadWorld(id));
        }
        ASSERT_NO_FATAL_FAILURE(CaptureSavedWindow(*fx.session, window));
        const auto& chunks =
            fx.session->GetFarWorldAuthorityProducer()->capture()->committed.chunks;
        ASSERT_EQ(chunks.size(), 1u);
        EXPECT_EQ(chunks.front()->get_coords(), edited);
        EXPECT_EQ(chunks.front()->sdf_data.front(), -3.0f);
    }
}

std::map<fs::path, std::string> SavedFiles(const fs::path& root) {
    std::map<fs::path, std::string> result;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            std::ifstream input(entry.path(), std::ios::binary);
            EXPECT_TRUE(input.good());
            result.emplace(entry.path().lexically_relative(root),
                           std::string(std::istreambuf_iterator<char>(input), {}));
        }
    }
    return result;
}

TEST(FarSavedWorld, RefusesCorruptAndForeignOverlaysBeforeEntryOrSave) {
    DurableFixture fx(true, true);
    ASSERT_TRUE(fx.created) << fx.error;
    ASSERT_TRUE(fx.session->SaveWorld());
    const auto root = fx.session->GetWorldSaveDir();
    ASSERT_FALSE(fs::exists(root / "far"));
    const auto id = fx.session->GetMetadata().worldId;
    const auto path = Far::FarOverlayPath(root, {1, 0, 0});
    std::string foreign_key, foreign_snapshot;
    ASSERT_EQ(Far::EncodeFarOverlay({{1, 2, 0}, 1, {}}, foreign_key), Far::FarOverlayError::None);
    ASSERT_EQ(Far::EncodeFarOverlay({{1, 0, 0}, 1, {}}, foreign_snapshot),
              Far::FarOverlayError::None);
    for (const auto& bytes : {std::string("FSV1"), foreign_key, foreign_snapshot}) {
        ASSERT_TRUE(Save::WorldSaveService::write_file_durably(path, bytes));
        const auto before = SavedFiles(root);
        EXPECT_FALSE(fx.session->LoadWorld(id));
        EXPECT_EQ(SavedFiles(root), before);
        EXPECT_FALSE(fx.session->LoadWorldStateFrom(root));
        EXPECT_FALSE(fx.session->SaveWorld());
        EXPECT_EQ(SavedFiles(root), before);
    }
    ASSERT_TRUE(fs::remove(path));
    EXPECT_TRUE(fx.session->SaveWorld());
}

// A single closed lattice corner shared by the five sample grids, outside spawn residency.
constexpr Far::FarVolumePosition kFarNode{1088, 576, 1088};
constexpr float kEditedDensity = -7.123f;
std::shared_ptr<Chunk> MakeFarEdit(int x) {
    auto chunk = std::make_shared<Chunk>(IVec3(x, 36, 68));
    chunk->set_state(ChunkState::Idle);
    chunk->sdf_data.assign(kLatticeSamples, 4.0f);
    chunk->sdf_data.front() = kEditedDensity;
    chunk->material_data.assign(kLatticeSamples, 11);
    chunk->mark_voxel_data_dirty();
    return chunk;
}

Far::FarTileKey SavedTile(std::uint8_t tier) {
    const auto edge = Far::FarTileEdgeMeters(tier);
    return {tier, kFarNode.x / edge, kFarNode.z / edge};
}

void ExpectSavedEdits(const fs::path& root) {
    Save::SnapshotIndex index;
    ASSERT_TRUE(Save::read_snapshot_index(root, index, nullptr));
    for (std::uint8_t tier = 1; tier <= 5; ++tier) {
        SCOPED_TRACE(static_cast<unsigned>(tier));
        const auto key = SavedTile(tier);
        const auto decoded = Far::ReadFarOverlay(root, key);
        ASSERT_EQ(decoded.error, Far::FarOverlayError::None);
        const auto path = Far::FarOverlayPath({}, key).generic_string();
        const auto member = std::ranges::find(index.members, path, &Save::SnapshotMember::path);
        ASSERT_NE(member, index.members.end());
        EXPECT_EQ(member->cls, Save::MemberClass::Derived);
        EXPECT_TRUE(member->present);
        EXPECT_EQ(decoded.tile.generation, member->generation);
        std::optional<Far::FarVolumeSample> sample;
        ASSERT_EQ(Far::SampleFarOverlay({&decoded.tile, 1}, tier, kFarNode, 0, 1, sample),
                  Far::FarOverlaySampleError::None);
        ASSERT_TRUE(sample.has_value());
        const auto value = sample.value_or(Far::FarVolumeSample{});
        EXPECT_EQ(value.density, Far::QuantizeFarDensity(kEditedDensity) / Far::kFsv1DensityScale);
        EXPECT_EQ(value.material, 11);
    }
}

TEST(FarSavedWorld, EveryTierSurvivesEvictionReopenAndAnotherEditInTheSameTile) {
    DurableFixture fx(true, true);
    ASSERT_TRUE(fx.created) << fx.error;
    auto chunk = MakeFarEdit(68);
    const auto coords = chunk->get_coords();
    const std::weak_ptr<Chunk> old_owner = chunk;
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
    const auto root = fx.session->GetWorldSaveDir();
    const auto id = fx.session->GetMetadata().worldId;
    ASSERT_TRUE(fx.session->SaveWorldState());
    ASSERT_NO_FATAL_FAILURE(ExpectSavedEdits(root));
    const auto original = SavedFiles(root / "far");
    ASSERT_TRUE(fx.session->SaveWorldState());
    EXPECT_EQ(SavedFiles(root / "far"), original);
    fx.world->debug_set_streaming_radius_cap(1);
    fx.Settle(fx.SpawnAnchor(), 4);
    ASSERT_FALSE(fx.world->find_streamed_chunk(coords));
    chunk.reset();
    ASSERT_TRUE(fx.session->LoadWorld(id));
    auto* world = fx.session->GetWorldSystem();
    ASSERT_TRUE(old_owner.expired());
    ASSERT_FALSE(world->find_streamed_chunk(coords));
    ASSERT_TRUE(world->snapshot_parked_chunks().empty());
    ASSERT_NO_FATAL_FAILURE(ExpectSavedEdits(root));
    // The next complete tile has a second contributor and only the new one is resident.
    ASSERT_TRUE(world->adopt_streamed_chunk(MakeFarEdit(72)));
    ASSERT_TRUE(fx.session->SaveWorldState());
    ASSERT_NO_FATAL_FAILURE(ExpectSavedEdits(root));
    ASSERT_TRUE(world->restore_authoritative_chunk(coords));
    const auto restored = world->find_streamed_chunk(coords);
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(restored->sdf_data.front(), kEditedDensity);
}

TEST(FarSavedWorld, ReopenedSessionBindsCommittedEditToFrozenFieldWithoutResidency) {
    DurableFixture fx(true, true);
    ASSERT_TRUE(fx.created) << fx.error;
    const auto chunk = MakeFarEdit(68);
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
    ASSERT_TRUE(fx.session->SaveWorld());
    const auto id = fx.session->GetMetadata().worldId;
    ASSERT_TRUE(fx.session->LoadWorld(id));
    const auto hash = fx.session->ComputeChunkStateHash();
    const auto key = SavedTile(1);
    Save::WorldSaveService::AuthorityWindow window;
    ASSERT_TRUE(Far::FarWorldAuthorityProducer::source_window({1, key.tx, key.tz}, window));
    ASSERT_NO_FATAL_FAILURE(CaptureSavedWindow(*fx.session, window));
    const auto binding = fx.session->AcquireFarWorldCaptureBinding();
    ASSERT_TRUE(binding.current());
    ASSERT_FALSE(binding.world->find_streamed_chunk(chunk->get_coords()));
    ASSERT_TRUE(binding.world->snapshot_parked_chunks().empty());
    ASSERT_TRUE(binding.producer->capture()->published.empty());
    ASSERT_EQ(binding.producer->capture()->committed.chunks.size(), 1u);
    constexpr auto caves = Far::FarCaveMode::BandLimited;
    constexpr auto numeric = Far::FarVolumeNumericProfile::LegacySigned16;
    const auto field = Far::WorldFarVolumeIdentity(*binding.world, caves, numeric, 4);
    const Far::FarVolumeRequest request{{1, key.tx, key.tz}, {576, 592}, field};
    const Far::FarFrozenCaptureLimits limits{1, 100'000, 2'000'000, 200'000, 32u * 1024u * 1024u};
    const auto pool = std::make_shared<Far::FarVolumeMemoryPool>(64u * 1024u * 1024u);
    std::shared_ptr<const Far::FarFrozenObservation> image;
    const auto result = binding.producer->compose_frozen(
        *binding.world, request, {field, caves, numeric, 4}, limits, pool, image);
    ASSERT_TRUE(result.ok()) << static_cast<int>(result.source) << " "
                             << static_cast<int>(result.capture);
    ASSERT_TRUE(image);
    EXPECT_EQ(image->durable_identity().generation,
              binding.producer->capture()->committed.generation);
    const auto sample = image->Sample(1, kFarNode);
    ASSERT_TRUE(sample.has_value());
    const auto value = sample.value_or(decltype(sample)::value_type{});
    EXPECT_EQ(value.density, Far::QuantizeFarDensity(kEditedDensity) / Far::kFsv1DensityScale);
    EXPECT_EQ(value.material, 11);
    EXPECT_EQ(fx.session->ComputeChunkStateHash(), hash);
}

TEST(FarSavedWorld, RefusesReencodedMemberButRebuildsMissingTileFromDiskOnlyEdit) {
    DurableFixture fx(true, true);
    ASSERT_TRUE(fx.created) << fx.error;
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(MakeFarEdit(68)));
    ASSERT_TRUE(fx.session->SaveWorld());
    const auto root = fx.session->GetWorldSaveDir();
    const auto id = fx.session->GetMetadata().worldId;
    const auto key = SavedTile(1);
    auto decoded = Far::ReadFarOverlay(root, key);
    ASSERT_EQ(decoded.error, Far::FarOverlayError::None);
    // Correct key, generation, length and CRC, but a foreign member digest.
    const auto brick = std::ranges::find(
        decoded.tile.bricks, Far::FarBrickState::Present, &Far::FarOverlayBrick::state);
    ASSERT_NE(brick, decoded.tile.bricks.end());
    brick->material.front() ^= 1;
    std::string bytes;
    ASSERT_EQ(Far::EncodeFarOverlay(decoded.tile, bytes), Far::FarOverlayError::None);
    const auto path = Far::FarOverlayPath(root, key);
    auto corrupt = bytes;
    corrupt.back() ^= 1;
    for (const auto& replacement : {corrupt, bytes}) {
        ASSERT_TRUE(Save::WorldSaveService::write_file_durably(path, replacement));
        const auto before = SavedFiles(root);
        EXPECT_FALSE(fx.session->LoadWorld(id));
        EXPECT_FALSE(fx.session->SaveWorld());
        EXPECT_EQ(SavedFiles(root), before);
    }
    ASSERT_TRUE(fs::remove(path));
    ASSERT_TRUE(fx.session->LoadWorld(id));
    ASSERT_TRUE(fx.session->SaveWorldState());
    ASSERT_NO_FATAL_FAILURE(ExpectSavedEdits(root));
}

TEST(FarSavedWorld, JoinedAbortRestoresOverlayAndChunkTogether) {
    DurableFixture fx(true, true);
    ASSERT_TRUE(fx.created) << fx.error;
    const auto chunk = MakeFarEdit(68);
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(chunk));
    ASSERT_TRUE(fx.session->SaveWorld());
    const auto root = fx.session->GetWorldSaveDir();
    const auto before = SavedFiles(root);
    chunk->sdf_data.front() = -15.0f;
    chunk->mark_voxel_data_dirty();
    Save::SaveTransaction transaction(root, 0, {}, Save::WorldSaveService::member_digest);
    ASSERT_TRUE(transaction.begin(nullptr));
    ASSERT_TRUE(fx.session->SaveWorld());
    EXPECT_TRUE(
        transaction.member_is_protected(Far::FarOverlayPath({}, SavedTile(1)).generic_string()));
    transaction.abort(nullptr);
    EXPECT_EQ(SavedFiles(root), before);
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
}

TEST(WorldDurableResidency, SessionSavesAndReloadsParkedEditedChunk) {
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    ASSERT_TRUE(fx.world->durable_residency());
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();
    const std::uint64_t recorded_hash = HashVec(edited->sdf_data);

    fx.Settle(fx.FarAnchor(), kSettleIterations);
    ASSERT_FALSE(fx.world->find_streamed_chunk(coords));
    ASSERT_EQ(fx.world->find_authoritative_chunk(coords), edited);

    ASSERT_TRUE(fx.session->SaveWorldState());
    EXPECT_FALSE(edited->is_voxel_data_dirty());

    // Match DurableFixture's explicit frame-water profile on both sides of the save.
    GameSession reloaded({}, GameSession::AuthorityProfileTestOnly{});
    reloaded.SetJobSystem(&fx.jobs);
    reloaded.SetRootPath(fx.root.root_string());
    reloaded.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(reloaded.LoadWorld(fx.session->GetMetadata().worldId));
    ASSERT_NE(reloaded.GetWorldSystem(), nullptr);
    const auto loaded = reloaded.GetWorldSystem()->find_streamed_chunk(coords);
    ASSERT_TRUE(loaded);
    EXPECT_EQ(HashVec(loaded->sdf_data), recorded_hash);
}

TEST(WorldDurableResidency, DeterministicWaterInitializationAndRefreshKeepAuthority) {
    Luminumbra::Systems::TerrainGenParams params{};
    params.rivers_enabled = false;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    Luminumbra::Systems::WaterSystem water(nullptr, &world);
    water.SetSimResolution(8);
    water.SetHydrology(true, 0, 0);
    entt::registry registry;
    const auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    chunk->set_state(ChunkState::Idle);
    chunk->heightmap_data.assign(17u * 17u, 10000.0f);
    chunk->mark_sdf_generated_current_params();
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    const std::unordered_map<Luminumbra::ChunkID, std::shared_ptr<Chunk>> chunks{
        {chunk->get_id(), chunk}};
    const auto inputs = world.water_authority_input_items();
    for (std::uint32_t tick = 0; tick < 3u; ++tick) {
        SCOPED_TRACE(tick);
        if (tick == 1) {
            // Historical grids may omit momentum; repairing it changes hashed state.
            chunk->water_edge_flux.clear();
        }
        if (tick == 2) {
            chunk->water_level_data.assign(64, -1.0f);
        }
        water.update(registry, chunks, true);
        ASSERT_TRUE(chunk->has_complete_water_state());
        EXPECT_EQ(chunk->water_depth_mm, std::vector<std::int32_t>(64, 0));
        EXPECT_EQ(chunk->water_edge_flux, std::vector<std::int32_t>(128, 0));
        EXPECT_EQ(chunk->ticks_below_threshold, tick + 1);
        EXPECT_EQ(chunk->water_revision(), tick == 2 ? 5u : 2u * (tick + 1u));
        EXPECT_TRUE(chunk->is_water_state_dirty());
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        world.sync_water_authority();
        EXPECT_TRUE(chunk->needs_authority());
        EXPECT_TRUE(chunk->has_water_authority());
        EXPECT_FALSE(chunk->is_water_state_dirty());
        EXPECT_EQ(world.water_authority_input_items(), inputs + tick + 1u);
    }
}

TEST(WorldDurableResidency, ReloadRestartsUnsavedWaterBesidePersistedSleepCounter) {
    using Luminumbra::Persistence::WorldSaveService;
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true, /*high_res=*/false);
    ASSERT_TRUE(fx.created) << fx.error;
    ASSERT_TRUE(fx.world->durable_residency());
    fx.world->clear_world(fx.physics);
    auto* water = fx.session->GetWaterSystem();
    ASSERT_NE(water, nullptr);
    ASSERT_EQ(water->sim_resolution(), 8);
    water->SetHydrology(true, 0, 0);
    water->SetWeatherRain(nullptr, 0);

    // A flat, dry generated column keeps depth and flux unchanged. Medium seeds
    // from these 17-by-17 heightmap nodes, including after regeneration.
    const auto generate = [](const IVec3& coords) {
        auto chunk = std::make_shared<Chunk>(coords);
        chunk->set_state(ChunkState::Idle);
        chunk->current_lod.store(0);
        chunk->heightmap_data.assign(std::size_t{17} * 17, 10000.0f);
        chunk->mark_sdf_generated_current_params();
        return chunk;
    };
    // Incremental saves include every resident in a dirty region. Straddle a
    // region boundary so the sleeping neighbour's region stays unsaved.
    const auto saved = generate(IVec3(WorldSaveService::kRegionChunkSpan - 1, 0, 0));
    saved->mark_water_state_dirty();
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(saved));
    // Establish the snapshot before the regenerable neighbour arrives, so later
    // saves exercise incremental selection rather than the initial cache write.
    ASSERT_TRUE(fx.session->SaveWorldState());
    ASSERT_TRUE(WorldSaveService::has_chunk_snapshot(fx.session->GetWorldSaveDir()));
    const auto unsaved = generate(IVec3(WorldSaveService::kRegionChunkSpan, 0, 0));
    ASSERT_TRUE(fx.world->adopt_streamed_chunk(unsaved));
    const std::unordered_map<Luminumbra::ChunkID, std::shared_ptr<Chunk>> uninterrupted{
        {saved->get_id(), saved}, {unsaved->get_id(), unsaved}};
    constexpr int kCalmTicksToSleep = 120;
    constexpr std::size_t kCellsPerChunk = 8u * 8u;
    // Only two chunks and 120 warmup updates; every update fits the solver window.
    for (int tick = 0; tick < kCalmTicksToSleep; ++tick) {
        water->update(fx.session->GetRegistry(), uninterrupted);
        ASSERT_EQ(water->cells_stepped_last_update(), 2u * kCellsPerChunk);
    }
    for (const auto& chunk : {saved, unsaved}) {
        ASSERT_TRUE(chunk->has_water_sim.load());
        ASSERT_TRUE(chunk->is_water_sleeping.load());
        ASSERT_EQ(chunk->ticks_below_threshold, kCalmTicksToSleep);
        ASSERT_EQ(chunk->water_bed_mm, std::vector<std::int32_t>(kCellsPerChunk, 10000000));
        ASSERT_EQ(chunk->water_sim_terrain_height, std::vector<float>(kCellsPerChunk, 10000.0f));
        ASSERT_EQ(chunk->water_depth_mm, std::vector<std::int32_t>(kCellsPerChunk, 0));
        ASSERT_EQ(chunk->water_edge_flux, std::vector<std::int32_t>(2u * kCellsPerChunk, 0));
    }
    ASSERT_TRUE(saved->has_water_authority());
    ASSERT_TRUE(saved->is_voxel_data_dirty());
    ASSERT_FALSE(unsaved->needs_authority());
    ASSERT_FALSE(unsaved->is_water_state_dirty());
    ASSERT_FALSE(unsaved->is_voxel_data_dirty());
    ASSERT_TRUE(fx.session->SaveWorldState());
    ExpectPersistedWaterAuthority(fx.session->GetWorldSaveDir(), saved->get_coords());
    const auto absent =
        WorldSaveService::read_chunk(fx.session->GetWorldSaveDir(), unsaved->get_coords(), true);
    ASSERT_EQ(absent.status, WorldSaveService::ChunkReadStatus::Absent) << absent.error;

    GameSession reloaded({}, GameSession::AuthorityProfileTestOnly{});
    reloaded.SetJobSystem(&fx.jobs);
    reloaded.SetRootPath(fx.root.root_string());
    reloaded.SetActiveRegionsEnabled(true);
    reloaded.SetWaterHighResEnabled(false);
    ASSERT_TRUE(reloaded.LoadWorld(fx.session->GetMetadata().worldId));
    ASSERT_EQ(reloaded.GetWorldSaveDir(), fx.session->GetWorldSaveDir());
    auto* loaded_world = reloaded.GetWorldSystem();
    ASSERT_NE(loaded_world, nullptr);
    // Outside the initial spawn window, durable chunks are restored on demand
    // through the same public path that streaming uses before generation.
    ASSERT_TRUE(loaded_world->restore_authoritative_chunk(saved->get_coords()));
    const auto restored = loaded_world->find_streamed_chunk(saved->get_coords());
    ASSERT_TRUE(restored);
    EXPECT_TRUE(restored->same_water_state(*saved));
    EXPECT_EQ(restored->ticks_below_threshold, saved->ticks_below_threshold);
    EXPECT_EQ(restored->is_water_sleeping.load(), saved->is_water_sleeping.load());
    ASSERT_FALSE(loaded_world->find_authoritative_chunk(unsaved->get_coords()));
    const auto regenerated = generate(unsaved->get_coords());
    ASSERT_TRUE(loaded_world->adopt_streamed_chunk(regenerated));
    EXPECT_FALSE(regenerated->has_water_sim.load());
    EXPECT_FALSE(regenerated->is_water_sleeping.load());
    EXPECT_EQ(regenerated->ticks_below_threshold, 0);
    const std::unordered_map<Luminumbra::ChunkID, std::shared_ptr<Chunk>> resumed{
        {restored->get_id(), restored}, {regenerated->get_id(), regenerated}};
    auto* loaded_water = reloaded.GetWaterSystem();
    ASSERT_NE(loaded_water, nullptr);
    loaded_water->SetHydrology(true, 0, 0);
    loaded_water->SetWeatherRain(nullptr, 0);

    // The uninterrupted pair stays asleep. After reload the neighbour takes 120
    // ticks to sleep, waking the saved chunk for one calm step each tick.
    // That chunk immediately sleeps again, without resetting its persisted counter.
    for (int tick = 1; tick <= kCalmTicksToSleep + 1; ++tick) {
        SCOPED_TRACE(tick);
        water->update(fx.session->GetRegistry(), uninterrupted);
        loaded_water->update(reloaded.GetRegistry(), resumed);
        EXPECT_EQ(water->cells_stepped_last_update(), 0u);
        EXPECT_EQ(loaded_water->cells_stepped_last_update(),
                  tick <= kCalmTicksToSleep ? 2u * kCellsPerChunk : 0u);
        EXPECT_EQ(saved->ticks_below_threshold, kCalmTicksToSleep);
        EXPECT_EQ(unsaved->ticks_below_threshold, kCalmTicksToSleep);
        EXPECT_TRUE(saved->is_water_sleeping.load());
        EXPECT_TRUE(unsaved->is_water_sleeping.load());
        EXPECT_EQ(restored->ticks_below_threshold,
                  kCalmTicksToSleep + std::min(tick, kCalmTicksToSleep));
        EXPECT_TRUE(restored->is_water_sleeping.load());
        EXPECT_EQ(regenerated->ticks_below_threshold, std::min(tick, kCalmTicksToSleep));
        EXPECT_EQ(regenerated->is_water_sleeping.load(), tick >= kCalmTicksToSleep);
        EXPECT_TRUE(water->dbg_mass_ok());
        EXPECT_TRUE(loaded_water->dbg_mass_ok());
        for (const auto& chunk : {saved, restored, regenerated}) {
            ExpectSameCalmWaterFields(*chunk, *unsaved);
        }
        EXPECT_FALSE(regenerated->needs_authority());
    }
}

TEST(WorldDurableResidency, RepeatedSuccessfulSavesLeaveSettledActivationElided) {
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.world->debug_set_streaming_radius_cap(1);
    const auto anchor = fx.SpawnAnchor();
    fx.Settle(anchor, kSettleIterations);
    // Streaming quiescence does not imply stationary water: active grids can
    // legitimately request a remesh later. Freeze simulation, then drain those
    // requests before measuring whether saves alone wake the settled scheduler.
    auto* water = fx.session->GetWaterSystem();
    ASSERT_NE(water, nullptr);
    water->SetBootPaused(true);
    fx.Settle(anchor, kSettleIterations);
    ASSERT_TRUE(water->mesh_invalidations().empty());
    ASSERT_TRUE(fx.world->get_streaming_telemetry_stats().quiescent());
    ASSERT_EQ(fx.world->parking_status().parked_count, 0u);
    ASSERT_EQ(fx.world->parking_status().blocked_dirty, 0u);
    ASSERT_FALSE(fx.world->persistence_save_requested());
    const auto generation = fx.world->debug_dirty_generation();
    const auto counters = fx.world->activation_index_counters();

    for (int save = 0; save < 3; ++save) {
        SCOPED_TRACE(save);
        ASSERT_TRUE(fx.session->SaveWorldState());
        EXPECT_TRUE(water->mesh_invalidations().empty());
        EXPECT_EQ(fx.world->debug_dirty_generation(), generation);
        for (int frame = 0; frame < 8; ++frame) {
            fx.Settle(anchor, 1);
            EXPECT_TRUE(water->mesh_invalidations().empty());
            EXPECT_EQ(fx.world->get_last_streaming_budget_stats().scheduled_generation, 0u);
            EXPECT_EQ(fx.world->debug_dirty_generation(), generation);
        }
        EXPECT_EQ(fx.world->activation_index_counters().columns_scanned, counters.columns_scanned);
        EXPECT_EQ(fx.world->activation_index_counters().index_updates, counters.index_updates);
        EXPECT_EQ(fx.world->activation_index_counters().span_cache_hits, counters.span_cache_hits);
        EXPECT_EQ(fx.world->activation_index_counters().span_cache_misses,
                  counters.span_cache_misses);
    }
}

TEST(WorldDurableResidency, FailedSessionSaveRearmsDirtyChunkForRetry) {
    DurableFixture fx(/*durable=*/true, /*active_regions=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.world->set_parked_bytes_limit(1);
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    ASSERT_TRUE(edited->is_voxel_data_dirty());
    const auto coords = edited->get_coords();
    const auto far_anchor = fx.FarAnchor();
    fx.Settle(far_anchor, kSettleIterations);
    ASSERT_EQ(fx.world->find_streamed_chunk(coords), edited);
    ASSERT_GE(fx.world->parking_status().blocked_dirty, 1u);
    ASSERT_TRUE(fx.world->persistence_save_requested());

    const auto before_failure = fx.world->debug_dirty_generation();
    Luminumbra::Persistence::WorldSaveService::set_before_active_regions_replace_for_testing(
        [] { return false; });
    const bool failed_save = fx.session->SaveWorldState();
    Luminumbra::Persistence::WorldSaveService::set_before_active_regions_replace_for_testing(
        nullptr);
    EXPECT_FALSE(failed_save);
    EXPECT_TRUE(edited->is_voxel_data_dirty());
    EXPECT_EQ(fx.session->GetPersistenceStatus().failures, 1u);
    EXPECT_EQ(fx.world->debug_dirty_generation(), before_failure + 1);
    fx.Settle(far_anchor, kSettleIterations);
    EXPECT_EQ(fx.world->find_streamed_chunk(coords), edited);
    EXPECT_EQ(fx.world->parking_status().parked_count, 0u);

    // An explicit retry rewrites the re-armed chunk and acknowledges it.
    // Streaming retries must not introduce a new water mutation after that acknowledgement.
    auto* water = fx.session->GetWaterSystem();
    ASSERT_NE(water, nullptr);
    water->SetBootPaused(true);
    const auto before_retry = fx.world->debug_dirty_generation();
    ASSERT_TRUE(fx.session->SaveWorldState());
    EXPECT_EQ(fx.world->debug_dirty_generation(), before_retry + 1);
    ASSERT_FALSE(edited->is_voxel_data_dirty());
    ASSERT_FALSE(edited->is_water_state_dirty());
    EXPECT_FALSE(fx.world->persistence_save_requested());
    fx.Settle(far_anchor, kSettleIterations);
    EXPECT_FALSE(fx.world->find_streamed_chunk(coords));
    EXPECT_FALSE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    const auto inventory = fx.world->durable_chunk_inventory();
    EXPECT_NE(std::find(inventory.begin(), inventory.end(), coords), inventory.end());
}

TEST(WorldDurableResidency, NonQuiescentChunkIsNotParked) {
    DurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kSettleIterations);

    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    const IVec3 coords = edited->get_coords();

    // A completed mesh-result marker is consumed by update(), so it cannot hold a
    // chunk non-quiescent across a settle loop. An unfinished generation state can.
    edited->set_state(Luminumbra::ChunkState::Loading);
    fx.Settle(fx.FarAnchor(), kSettleIterations);
    EXPECT_EQ(fx.world->find_streamed_chunk(coords), edited);
    const auto parked = fx.world->snapshot_parked_chunks();
    EXPECT_EQ(std::find(parked.begin(), parked.end(), edited), parked.end());
    edited->set_state(Luminumbra::ChunkState::Idle);
}

// Real generated terrain, but no unrelated caves, structures, biome relief or erosion bakes.
// A dry plane at Y=8 puts the radius-3 spawn edit wholly inside one chunk (spawn X/Z=8),
// above sea level and away from chunk seams. The SDF, mesh, collision and save paths still run.
constexpr char kResidencyPreset[] = R"({
    "schema_rev": 6,
    "generation_params": {
        "terrain": {
            "base_frequency": 0.01,
            "base_amplitude": 0.0,
            "octaves": 1,
            "persistence": 0.5,
            "lacunarity": 2.0,
            "height_offset": 8.0,
            "shaping": {
                "peaks_amplitude": 0.0,
                "domain_warp_amplitude": 0.0,
                "continental_spline": [[-1.0, 0.0], [1.0, 0.0]]
            },
            "hydro": {"enabled": false}
        },
        "features": {
            "caves_enabled": false,
            "cave_frequency": 0.02
        }
    }
})";

// Temp root containing the dry preset and its worldgen dependencies.
// The root is unique per fixture instance; the destructor removes the tree.
class DryResidencyRoot {
public:
    DryResidencyRoot() {
        root_ = Luminumbra::TestSupport::CreateUniqueTempDirectory("dry_residency_");
        fs::create_directories(root_ / "worlds" / "atlas" / "presets");
        std::ofstream preset;
        preset.exceptions(std::ios::failbit | std::ios::badbit);
        preset.open(root_ / "worlds" / "atlas" / "presets" / "durable.json");
        preset << kResidencyPreset;
        preset.close();
        Luminumbra::TestSupport::CopyWorldgenTestData(LUMINUMBRA_SOURCE_ROOT, root_);
    }
    ~DryResidencyRoot() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    [[nodiscard]] std::string root_string() const {
        return root_.string() + static_cast<char>(fs::path::preferred_separator);
    }

private:
    fs::path root_;
};

// A radius-1 disc streams five columns, each with the surface chunk and its two
// vertical neighbours. Editing also builds the production radius-2 square (75 chunks);
// the far anchor still evicts that entire band. The SDF edit touches one chunk;
// its coupled water-bed edit can make the other two chunks in that column authoritative too.
constexpr int kDryStreamRadiusCap = 1;
// Far anchor distance in chunks along X: well outside radius + 2 of the spawn anchor.
constexpr float kDryFarChunks = 40.0f;
// Activation runs every four updates. Three passes suffice for this small set:
// generate/restore, mesh and drain, then retry any eviction deferred by in-flight work.
// Each update explicitly drains the real streaming jobs, independent of worker timing.
constexpr int kDrySettleIterations = 12;

// One headless world per TEST. Member order: root outlives the session, the job
// system outlives the session, and the destructor tears the session down before
// shutting the job system down.
class DryDurableFixture {
public:
    explicit DryDurableFixture(bool durable, bool active_regions = false) {
        // CTest runs cases in separate processes; bound each small fixture's worker pool.
        jobs.startup(2);
        session = std::make_unique<GameSession>();
        // This fixture requires dry, regenerable water; weather rain is enabled by default.
        session->SetWeatherRainEnabled(false);
        session->SetActiveRegionsEnabled(active_regions);
        session->SetJobSystem(&jobs);
        session->SetRootPath(root.root_string());
        created = session->CreateWorld("DurableResidency", "12345", "durable");
        if (!created) {
            error = "CreateWorld failed";
            return;
        }
        world = session->GetWorldSystem();
        if (world == nullptr) {
            created = false;
            error = "no world system";
            return;
        }
        world->debug_set_streaming_radius_cap(kDryStreamRadiusCap);
        if (!active_regions) {
            world->set_durable_residency(durable);
        }
        physics = session->GetPhysicsSystem();
        spawn = session->GetMetadata().spawnPoint;
    }
    ~DryDurableFixture() {
        session.reset();
        jobs.shutdown();
    }
    DryDurableFixture(const DryDurableFixture&) = delete;
    DryDurableFixture& operator=(const DryDurableFixture&) = delete;

    Vec3 AnchorAt(float x, float z) {
        return Vec3(x, world->GetTerrainHeightAt(x, z) + 2.0f, z);
    }
    Vec3 SpawnAnchor() {
        return AnchorAt(spawn.x, spawn.z);
    }
    Vec3 FarAnchor() {
        return AnchorAt(spawn.x + kDryFarChunks * static_cast<float>(Luminumbra::CHUNK_SIZE_X),
                        spawn.z);
    }
    Vec3 SpawnSurfacePoint() {
        return Vec3(spawn.x, world->GetTerrainHeightAt(spawn.x, spawn.z), spawn.z);
    }

    void Settle(const Vec3& anchor, int iterations) {
        for (int i = 0; i < iterations; ++i) {
            world->update(session->GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
        }
    }

    // First resident chunk whose SDF is an edited / loaded authority.
    std::shared_ptr<Chunk> ResidentLoadedChunk() {
        for (const auto& chunk : world->snapshot_streamed_chunks()) {
            if (chunk && chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited)
                return chunk;
        }
        return nullptr;
    }

    // Spawn-surface edit, then the first resident LoadedOrEdited chunk (or null).
    std::shared_ptr<Chunk> EditAtSpawnAndFindEdited() {
        const int modified = world->EditTerrainVoxel(SpawnSurfacePoint(), 3.0f, false, physics);
        if (modified <= 0)
            return nullptr;
        return ResidentLoadedChunk();
    }

    DryResidencyRoot root;
    JobSystem jobs;
    std::unique_ptr<GameSession> session;
    SHIELD_WorldSystem* world = nullptr;
    Luminumbra::Systems::PhysicsSystem* physics = nullptr;
    Vec3 spawn{};
    bool created = false;
    std::string error;
};

TEST(WorldDurableResidency, DryTerrainParksTheEditAndDiscardsRegenerableChunks) {
    DryDurableFixture fx(/*durable=*/true);
    ASSERT_TRUE(fx.created) << fx.error;
    fx.Settle(fx.SpawnAnchor(), kDrySettleIterations);
    const auto pristine = fx.world->snapshot_streamed_chunks();
    ASSERT_FALSE(pristine.empty());
    for (const auto& chunk : pristine) {
        ASSERT_TRUE(chunk);
        ASSERT_FALSE(chunk->needs_authority());
    }
    // Dry terrain has no naturally moving water; include an actual edit so the
    // authoritative half of this contract cannot pass with an empty parked set.
    const auto edited = fx.EditAtSpawnAndFindEdited();
    ASSERT_TRUE(edited);
    std::vector<std::shared_ptr<Chunk>> regenerable;
    for (const auto& chunk : pristine) {
        if (!chunk->needs_authority())
            regenerable.push_back(chunk);
    }
    ASSERT_FALSE(regenerable.empty());
    fx.Settle(fx.FarAnchor(), kDrySettleIterations);
    EXPECT_TRUE(Contains(fx.world->snapshot_parked_chunks(), edited.get()));
    for (const auto& chunk : regenerable)
        EXPECT_FALSE(fx.world->find_authoritative_chunk(chunk->get_coords()));
    // Water that moved makes a chunk authoritative; everything else is regenerable and erased.
    for (const auto& parked : fx.world->snapshot_parked_chunks()) {
        ASSERT_TRUE(parked);
        EXPECT_TRUE(parked->needs_authority());
    }
}

} // namespace

namespace {
using CanonicalTerrain = Luminumbra::world::SimulationTerrain;
using TerrainAdmission = CanonicalTerrain::Admission;
using TerrainSave = Luminumbra::Persistence::WorldSaveService;

class CanonicalTerrainRoot {
public:
    fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("canonical_terrain_");
    ~CanonicalTerrainRoot() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

std::shared_ptr<Chunk> CanonicalPlane(IVec3 coords) {
    auto chunk = std::make_shared<Chunk>(coords);
    chunk->sdf_data.resize(CanonicalTerrain::kLatticeSamples);
    for (int z = 0; z < 17; ++z)
        for (int y = 0; y < 17; ++y)
            for (int x = 0; x < 17; ++x)
                chunk->sdf_data[static_cast<std::size_t>(x + 17 * y + 289 * z)] =
                    static_cast<float>(coords.y * 16 + y) - 8.0f;
    chunk->set_state(ChunkState::Idle);
    chunk->mark_voxel_data_dirty();
    return chunk;
}

Luminumbra::Systems::TerrainGenParams CanonicalParams() {
    Luminumbra::Systems::TerrainGenParams params;
    params.biomes_enabled = false;
    params.structures_enabled = false;
    params.hydro_enabled = false;
    params.caves_enabled = false;
    params.surface_breaks_enabled = false;
    params.island_mask_enabled = false;
    params.cliffs_enabled = false;
    params.rivers_enabled = false;
    params.lakes_enabled = false;
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.domain_warp_amplitude = 0;
    params.height_offset = 8;
    return params;
}
} // namespace

TEST(WorldDurableResidency, CanonicalAuthorityOwnsSavedBytesAcrossEvictionAndSourceRemoval) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    const auto first = CanonicalPlane({0, 0, 0});
    const auto second = CanonicalPlane({1, 0, 0});
    ASSERT_TRUE(disk.insert_chunk(first));
    ASSERT_TRUE(disk.insert_chunk(second));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    SHIELD_WorldSystem world(nullptr, nullptr, CanonicalParams(), 42);
    EXPECT_EQ(world.simulation_terrain(), nullptr);
    std::string error;
    ASSERT_TRUE(world.EnableSimulationTerrain(root.path, {}, error)) << error;
    EXPECT_FALSE(world.EnableSimulationTerrain(root.path / "missing", {}, error));
    const std::array<CanonicalTerrain::Key, 2> keys{{{0, 0, 0}, {1, 0, 0}}};
    ASSERT_EQ(world.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
    ASSERT_TRUE(world.adopt_streamed_chunk(first));
    ASSERT_TRUE(world.adopt_streamed_chunk(second));
    const auto* terrain = world.simulation_terrain();
    ASSERT_NE(terrain, nullptr);
    EXPECT_EQ(terrain->first_surface(16000, 8000, 15000, 0).y_mm, 8000);
    auto left = first->sdf_data;
    auto right = second->sdf_data;
    // Both copies of the shared node must change in one transaction.
    left[16 + 17 * 8 + 289 * 8] = 2;
    right[17 * 8 + 289 * 8] = 2;
    const std::array<SHIELD_WorldSystem::TerrainVoxelReplacement, 2> edits{
        {{first, left, {}}, {second, right, {}}}};
    ASSERT_EQ(world.PublishTerrainVoxelEdits(edits), TerrainAdmission::Accepted);
    EXPECT_TRUE(terrain->matches(keys[0], left));
    EXPECT_TRUE(terrain->matches(keys[1], right));
    EXPECT_EQ(first->sdf_data, left);
    EXPECT_EQ(second->sdf_data, right);
    const auto work = world.simulation_terrain_work();
    EXPECT_EQ(work.source_windows, 2u);
    EXPECT_EQ(work.generated_lattices, 0u);
    const auto bytes = terrain->owned_bytes();
    world.clear_world(nullptr);
    ASSERT_FALSE(world.find_streamed_chunk({0, 0, 0}));
    fs::remove_all(root.path);
    // Retained admissions and settling queries cannot reopen the removed source or regenerate.
    const auto expected = terrain->first_surface(16000, 8000, 15000, 0);
    ASSERT_EQ(expected.status, CanonicalTerrain::Status::Surface);
    for (int settle = 0; settle < 64; ++settle) {
        ASSERT_EQ(world.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
        const auto result = terrain->first_surface(16000, 8000, 15000, 0);
        EXPECT_EQ(result.y_mm, expected.y_mm);
        EXPECT_EQ(result.visits, expected.visits);
        EXPECT_EQ(result.visits.samples, result.visits.cells * 8);
    }
    EXPECT_EQ(world.simulation_terrain_work(), work);
    EXPECT_EQ(terrain->owned_bytes(), bytes);
    EXPECT_THROW(world.set_seed(43), std::logic_error);
    EXPECT_THROW(world.set_params(CanonicalParams()), std::logic_error);
}

TEST(WorldDurableResidency, CanonicalPublicationRefusesEveryInvalidBatchBeforeAnyLiveChange) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    const auto first = CanonicalPlane({0, 0, 0});
    const auto second = CanonicalPlane({1, 0, 0});
    ASSERT_TRUE(disk.insert_chunk(first));
    ASSERT_TRUE(disk.insert_chunk(second));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    SHIELD_WorldSystem world(nullptr, nullptr, CanonicalParams(), 42);
    std::string error;
    ASSERT_TRUE(world.EnableSimulationTerrain(root.path, {}, error)) << error;
    const std::array<CanonicalTerrain::Key, 2> keys{{{0, 0, 0}, {1, 0, 0}}};
    ASSERT_EQ(world.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
    ASSERT_TRUE(world.adopt_streamed_chunk(first));
    ASSERT_TRUE(world.adopt_streamed_chunk(second));
    const auto original = first->sdf_data;
    auto edited = original;
    edited[16 + 17 * 8 + 289 * 8] = 2;
    const auto revision = world.far_lod_authority_revision();
    const auto voxel_revision = first->voxel_revision();
    // A late malformed member cannot leave the earlier valid replacement behind.
    const std::array<SHIELD_WorldSystem::TerrainVoxelReplacement, 2> partial{
        {{first, edited, {}}, {second, std::span(original).first(1), {}}}};
    EXPECT_EQ(world.PublishTerrainVoxelEdits(partial), TerrainAdmission::Unavailable);
    const SHIELD_WorldSystem::TerrainVoxelReplacement seam{first, edited, {}};
    EXPECT_EQ(world.PublishTerrainVoxelEdits(std::span(&seam, 1)), TerrainAdmission::Unavailable);
    const std::array<SHIELD_WorldSystem::TerrainVoxelReplacement, 2> duplicate{{seam, seam}};
    EXPECT_EQ(world.PublishTerrainVoxelEdits(duplicate), TerrainAdmission::Unavailable);
    edited[0] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(world.PublishTerrainVoxelEdits(std::span(&seam, 1)), TerrainAdmission::Unavailable);
    edited = original;
    const std::array<Luminumbra::u8, 1> material{{1}};
    const SHIELD_WorldSystem::TerrainVoxelReplacement bad_material{first, edited, material};
    EXPECT_EQ(world.PublishTerrainVoxelEdits(std::span(&bad_material, 1)),
              TerrainAdmission::Unavailable);
    const SHIELD_WorldSystem::TerrainVoxelReplacement wrong_identity{
        CanonicalPlane({0, 0, 0}), edited, {}};
    EXPECT_EQ(world.PublishTerrainVoxelEdits(std::span(&wrong_identity, 1)),
              TerrainAdmission::Unavailable);
    EXPECT_EQ(world.PublishTerrainVoxelEdits({}), TerrainAdmission::Unavailable);
    std::array<SHIELD_WorldSystem::TerrainVoxelReplacement, CanonicalTerrain::kMaxBatch + 1>
        excessive{};
    EXPECT_EQ(world.PublishTerrainVoxelEdits(excessive), TerrainAdmission::WorkLimit);
    EXPECT_EQ(first->sdf_data, original);
    EXPECT_EQ(first->voxel_revision(), voxel_revision);
    EXPECT_EQ(world.far_lod_authority_revision(), revision);
    ASSERT_TRUE(world.simulation_terrain());
    EXPECT_TRUE(world.simulation_terrain()->matches(keys[0], original));
}

TEST(WorldDurableResidency, CanonicalAdmissionDistinguishesAbsentPartialCorruptAndStaleSources) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    const auto saved = CanonicalPlane({0, 0, 0});
    ASSERT_TRUE(disk.insert_chunk(saved));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    const auto params = CanonicalParams();
    SHIELD_WorldSystem absent(nullptr, nullptr, params, 42);
    SHIELD_WorldSystem stale(nullptr, nullptr, params, 42);
    SHIELD_WorldSystem corrupt(nullptr, nullptr, params, 42);
    std::string error;
    ASSERT_TRUE(absent.EnableSimulationTerrain(root.path, {}, error)) << error;
    ASSERT_TRUE(stale.EnableSimulationTerrain(root.path, {}, error)) << error;
    ASSERT_TRUE(corrupt.EnableSimulationTerrain(root.path, {}, error)) << error;
    const std::array<CanonicalTerrain::Key, 1> missing{{{4, 0, 0}}};
    ASSERT_EQ(absent.AdmitSimulationTerrain(missing), TerrainAdmission::Accepted);
    EXPECT_EQ(absent.simulation_terrain_work().generated_lattices, 1u);
    ASSERT_TRUE(absent.simulation_terrain());
    EXPECT_EQ(absent.simulation_terrain()->first_surface(72000, 8000, 15000, 0).status,
              CanonicalTerrain::Status::Surface);
    saved->sdf_data[0] -= 1;
    saved->mark_voxel_data_dirty();
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    const std::array<CanonicalTerrain::Key, 1> present{{{0, 0, 0}}};
    EXPECT_EQ(stale.AdmitSimulationTerrain(present), TerrainAdmission::Unavailable);
    EXPECT_EQ(stale.simulation_terrain()->lattice_count(), 0u);
    EXPECT_EQ(stale.simulation_terrain_work().generated_lattices, 0u);
    const auto region = TerrainSave::region_file_path(root.path, 0, 0);
    {
        std::ofstream broken(region, std::ios::binary | std::ios::trunc);
        broken << "partial";
    }
    EXPECT_EQ(corrupt.AdmitSimulationTerrain(present), TerrainAdmission::Unavailable);
    EXPECT_EQ(corrupt.simulation_terrain()->lattice_count(), 0u);
    EXPECT_EQ(corrupt.simulation_terrain_work().generated_lattices, 0u);
    SHIELD_WorldSystem rejected(nullptr, nullptr, params, 42);
    EXPECT_FALSE(rejected.EnableSimulationTerrain(root.path, {}, error));
    EXPECT_EQ(rejected.simulation_terrain(), nullptr);

    CanonicalTerrainRoot partial_root;
    Luminumbra::WorldStreamingState partial_disk;
    auto partial = CanonicalPlane({0, 0, 0});
    partial->sdf_data.clear();
    partial->heightmap_data.assign(17u * 17u, 8);
    ASSERT_TRUE(partial_disk.insert_chunk(partial));
    ASSERT_TRUE(TerrainSave{}.save_world(partial_disk, partial_root.path));
    SHIELD_WorldSystem partial_world(nullptr, nullptr, params, 42);
    // Legacy admission validates expected terrain authority before publishing the source.
    EXPECT_FALSE(partial_world.EnableSimulationTerrain(partial_root.path, {}, error));
    EXPECT_EQ(partial_world.simulation_terrain(), nullptr);
    EXPECT_EQ(partial_world.simulation_terrain_work().generated_lattices, 0u);
}

TEST(WorldDurableResidency, CanonicalBoundsRefuseWithoutRetainingPartialAdmissions) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(CanonicalPlane({0, 0, 0})));
    ASSERT_TRUE(disk.insert_chunk(CanonicalPlane({1, 0, 0})));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    SHIELD_WorldSystem world(nullptr, nullptr, CanonicalParams(), 42);
    std::string error;
    ASSERT_TRUE(
        world.EnableSimulationTerrain(root.path, {.lattices = 1, .owned_bytes = 100000}, error));
    const std::array<CanonicalTerrain::Key, 2> keys{{{0, 0, 0}, {1, 0, 0}}};
    EXPECT_EQ(world.AdmitSimulationTerrain(keys), TerrainAdmission::WorkLimit);
    EXPECT_EQ(world.simulation_terrain()->lattice_count(), 0u);
    EXPECT_EQ(world.AdmitSimulationTerrain(std::span(keys).first(1)), TerrainAdmission::Accepted);
    const auto work = world.simulation_terrain_work();
    const std::array<CanonicalTerrain::Key, 2> duplicate{{keys[0], keys[0]}};
    const std::array<CanonicalTerrain::Key, 1> outside{{{2001, 0, 0}}};
    std::array<CanonicalTerrain::Key, CanonicalTerrain::kMaxBatch + 1> excessive{};
    EXPECT_EQ(world.AdmitSimulationTerrain(duplicate), TerrainAdmission::Unavailable);
    EXPECT_EQ(world.AdmitSimulationTerrain(outside), TerrainAdmission::Unavailable);
    EXPECT_EQ(world.AdmitSimulationTerrain(excessive), TerrainAdmission::WorkLimit);
    EXPECT_EQ(world.AdmitSimulationTerrain({}), TerrainAdmission::Unavailable);
    EXPECT_EQ(world.simulation_terrain_work(), work);
    CanonicalTerrain tiny({.lattices = 2, .owned_bytes = 50000});
    const auto first = CanonicalPlane({0, 0, 0});
    const auto second = CanonicalPlane({1, 0, 0});
    const std::array<CanonicalTerrain::Lattice, 2> records{
        {{keys[0], first->sdf_data}, {keys[1], second->sdf_data}}};
    ASSERT_EQ(tiny.admit(records), TerrainAdmission::Accepted);
    // Two replacements require staging space as well as the two retained records.
    EXPECT_EQ(tiny.admit(records), TerrainAdmission::WorkLimit);
    EXPECT_TRUE(tiny.matches(keys[0], first->sdf_data));
}

TEST(WorldDurableResidency, CanonicalGenerationRetainsResolvedBiomeAndStructureDependencies) {
    CanonicalTerrainRoot root;
    Luminumbra::TestSupport::CopyWorldgenTestData(LUMINUMBRA_SOURCE_ROOT, root.path);
    Luminumbra::WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(CanonicalPlane({0, 0, 0})));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    auto params = CanonicalParams();
    params.biomes_enabled = true;
    params.structures_enabled = true;
    params.biome_table_path = (root.path / "data/common/biomes.json").generic_string();
    params.structures_data_dir = (root.path / "data/common/structures").generic_string();
    SHIELD_WorldSystem world(nullptr, nullptr, params, 42);
    ASSERT_TRUE(world.biomes_enabled());
    ASSERT_TRUE(world.structures_enabled());
    std::string error;
    ASSERT_TRUE(world.EnableSimulationTerrain(root.path, {}, error)) << error;
    const auto site = world.LocateStructure("cairn", 400, 400, 4);
    if (!site) {
        FAIL() << "expected a cairn site";
        return;
    }
    const auto coords = SHIELD_WorldSystem::world_to_chunk_coords(
        Vec3(static_cast<float>(site->origin.x), 8, static_cast<float>(site->origin.z)));
    Chunk expected(coords);
    world.GenerateChunkData(expected, 1);
    ASSERT_FALSE(expected.material_data.empty());
    fs::remove_all(root.path / "data");
    const std::array<CanonicalTerrain::Key, 1> keys{{{coords.x, coords.y, coords.z}}};
    ASSERT_EQ(world.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
    ASSERT_TRUE(world.simulation_terrain());
    EXPECT_TRUE(world.simulation_terrain()->matches(keys[0], expected.sdf_data));
    EXPECT_EQ(world.simulation_terrain_work().generated_lattices, 1u);
}

TEST(WorldDurableResidency, CanonicalSelectedTerraformRefusesBeforeEditingAnUnpreparedLattice) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    const auto chunk = CanonicalPlane({0, 0, 0});
    ASSERT_TRUE(disk.insert_chunk(chunk));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    SHIELD_WorldSystem world(nullptr, nullptr, CanonicalParams(), 42);
    std::string error;
    ASSERT_TRUE(world.EnableSimulationTerrain(root.path, {}, error)) << error;
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    const auto original = chunk->sdf_data;
    const auto revision = world.far_lod_authority_revision();
    EXPECT_EQ(world.EditTerrainVoxel(Vec3(8, 8, 8), 2, false, nullptr), 0);
    EXPECT_EQ(chunk->sdf_data, original);
    EXPECT_EQ(world.far_lod_authority_revision(), revision);
    const std::array<CanonicalTerrain::Key, 1> keys{{{0, 0, 0}}};
    ASSERT_EQ(world.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
    EXPECT_EQ(
        world.EditTerrainVoxel(Vec3(std::numeric_limits<float>::infinity()), 2, false, nullptr), 0);
    EXPECT_EQ(chunk->sdf_data, original);
    EXPECT_EQ(world.far_lod_authority_revision(), revision);
}

TEST(WorldDurableResidency, LivePublicationStagesAliasedInputsAndMaterialChannels) {
    SHIELD_WorldSystem world(nullptr, nullptr, CanonicalParams(), 42);
    const auto first = CanonicalPlane({0, 0, 0});
    const auto second = CanonicalPlane({1, 0, 0});
    first->sdf_data[1] = 1;
    second->sdf_data[1] = 2;
    first->material_data.assign(CanonicalTerrain::kLatticeSamples, 3);
    second->material_data.assign(CanonicalTerrain::kLatticeSamples, 4);
    const auto original_first = first->sdf_data;
    const auto original_second = second->sdf_data;
    ASSERT_TRUE(world.adopt_streamed_chunk(first));
    ASSERT_TRUE(world.adopt_streamed_chunk(second));
    const std::array<SHIELD_WorldSystem::TerrainVoxelReplacement, 2> edits{
        {{first, second->sdf_data, second->material_data},
         {second, first->sdf_data, first->material_data}}};
    ASSERT_EQ(world.PublishTerrainVoxelEdits(edits), TerrainAdmission::Accepted);
    EXPECT_EQ(first->sdf_data, original_second);
    EXPECT_EQ(second->sdf_data, original_first);
    EXPECT_EQ(first->material_data,
              std::vector<Luminumbra::u8>(CanonicalTerrain::kLatticeSamples, 4));
    EXPECT_EQ(second->material_data,
              std::vector<Luminumbra::u8>(CanonicalTerrain::kLatticeSamples, 3));
}

TEST(WorldDurableResidency, CanonicalTerraformPublishesTheSameCarveAndFillAsLiveTerrain) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(CanonicalPlane({0, 0, 0})));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    JobSystem jobs;
    jobs.startup(2);
    {
        SHIELD_WorldSystem selected(&jobs, nullptr, CanonicalParams(), 42);
        SHIELD_WorldSystem historical(&jobs, nullptr, CanonicalParams(), 42);
        const auto canonical_chunk = CanonicalPlane({0, 0, 0});
        const auto live_chunk = CanonicalPlane({0, 0, 0});
        ASSERT_TRUE(selected.adopt_streamed_chunk(canonical_chunk));
        ASSERT_TRUE(historical.adopt_streamed_chunk(live_chunk));
        std::string error;
        ASSERT_TRUE(selected.EnableSimulationTerrain(root.path, {}, error)) << error;
        const std::array<CanonicalTerrain::Key, 1> keys{{{0, 0, 0}}};
        ASSERT_EQ(selected.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
        for (const bool fill : {false, true}) {
            EXPECT_EQ(selected.EditTerrainVoxel(Vec3(8, 8, 8), 2, fill, nullptr), 1);
            EXPECT_EQ(historical.EditTerrainVoxel(Vec3(8, 8, 8), 2, fill, nullptr), 1);
            EXPECT_EQ(canonical_chunk->sdf_data, live_chunk->sdf_data);
            EXPECT_EQ(canonical_chunk->material_data, live_chunk->material_data);
            EXPECT_TRUE(selected.simulation_terrain()->matches(keys[0], canonical_chunk->sdf_data));
        }
    }
    jobs.shutdown();
}

TEST(WorldDurableResidency, CanonicalTerraformIncludesTheNegativeSideOfAnExactMinimumFace) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    const auto left = CanonicalPlane({0, 0, 0});
    const auto right = CanonicalPlane({1, 0, 0});
    ASSERT_TRUE(disk.insert_chunk(left));
    ASSERT_TRUE(disk.insert_chunk(right));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    JobSystem jobs;
    jobs.startup(2);
    {
        SHIELD_WorldSystem world(&jobs, nullptr, CanonicalParams(), 42);
        ASSERT_TRUE(world.adopt_streamed_chunk(left));
        ASSERT_TRUE(world.adopt_streamed_chunk(right));
        std::string error;
        ASSERT_TRUE(world.EnableSimulationTerrain(root.path, {}, error)) << error;
        const std::array<CanonicalTerrain::Key, 2> keys{{{0, 0, 0}, {1, 0, 0}}};
        ASSERT_EQ(world.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
        // The minimum X is exactly 16, and the shared node is below the surface.
        ASSERT_EQ(world.EditTerrainVoxel(Vec3(18, 7, 8), 2, false, nullptr), 2);
        const auto left_node = static_cast<std::size_t>(16 + 17 * 7 + 289 * 8);
        const auto right_node = static_cast<std::size_t>(17 * 7 + 289 * 8);
        EXPECT_EQ(left->sdf_data[left_node], 0);
        EXPECT_EQ(right->sdf_data[right_node], 0);
        EXPECT_TRUE(world.simulation_terrain()->matches(keys[0], left->sdf_data));
        EXPECT_TRUE(world.simulation_terrain()->matches(keys[1], right->sdf_data));
    }
    jobs.shutdown();
}

namespace {
// Everything a terrain edit leaves behind outside the SDF bytes themselves.
struct TerrainEditSideEffects {
    std::vector<IVec3> observed;
    std::uint64_t collision_edit_revision = 0;
    std::uint64_t collision_sdf_samples = 0;
    std::uint64_t terrain_edit_revision = 0;
    std::uint64_t far_authority_revision = 0;
    std::vector<std::uint64_t> region_revisions;
    std::uint64_t voxel_revision_left = 0;
    std::uint64_t voxel_revision_right = 0;

    bool operator==(const TerrainEditSideEffects& other) const {
        return std::tuple(observed.size(),
                          collision_edit_revision,
                          collision_sdf_samples,
                          terrain_edit_revision,
                          far_authority_revision,
                          region_revisions,
                          voxel_revision_left,
                          voxel_revision_right) == std::tuple(other.observed.size(),
                                                              other.collision_edit_revision,
                                                              other.collision_sdf_samples,
                                                              other.terrain_edit_revision,
                                                              other.far_authority_revision,
                                                              other.region_revisions,
                                                              other.voxel_revision_left,
                                                              other.voxel_revision_right) &&
               std::equal(observed.begin(),
                          observed.end(),
                          other.observed.begin(),
                          other.observed.end(),
                          [](const IVec3& a, const IVec3& b) { return a == b; });
    }
};

TerrainEditSideEffects CaptureTerrainEditSideEffects(const SHIELD_WorldSystem& world,
                                                     const Chunk& left,
                                                     const Chunk& right,
                                                     std::vector<IVec3> observed) {
    TerrainEditSideEffects effects;
    effects.observed = std::move(observed);
    effects.collision_edit_revision = world.collision_edit_revision();
    effects.collision_sdf_samples = world.simulation_collision_sdf_samples();
    effects.terrain_edit_revision = world.terrain_edit_revision();
    effects.far_authority_revision = world.far_lod_authority_revision();
    for (int rz = -1; rz <= 1; ++rz)
        for (int rx = -1; rx <= 1; ++rx)
            effects.region_revisions.push_back(world.far_lod_region_authority_revision(rx, rz));
    effects.voxel_revision_left = left.voxel_revision();
    effects.voxel_revision_right = right.voxel_revision();
    return effects;
}
} // namespace

TEST(WorldDurableResidency, CanonicalTerraformLeavesTheSameSideEffectsAsTheHistoricalEdit) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(CanonicalPlane({0, 0, 0})));
    ASSERT_TRUE(disk.insert_chunk(CanonicalPlane({1, 0, 0})));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    JobSystem jobs;
    jobs.startup(2);
    {
        SHIELD_WorldSystem selected(&jobs, nullptr, CanonicalParams(), 42);
        SHIELD_WorldSystem historical(&jobs, nullptr, CanonicalParams(), 42);
        const auto selected_left = CanonicalPlane({0, 0, 0});
        const auto selected_right = CanonicalPlane({1, 0, 0});
        const auto live_left = CanonicalPlane({0, 0, 0});
        const auto live_right = CanonicalPlane({1, 0, 0});
        ASSERT_TRUE(selected.adopt_streamed_chunk(selected_left));
        ASSERT_TRUE(selected.adopt_streamed_chunk(selected_right));
        ASSERT_TRUE(historical.adopt_streamed_chunk(live_left));
        ASSERT_TRUE(historical.adopt_streamed_chunk(live_right));
        std::vector<IVec3> selected_observed;
        std::vector<IVec3> live_observed;
        selected.SetVoxelEditObserver(
            [&selected_observed](const IVec3& coords) { selected_observed.push_back(coords); });
        historical.SetVoxelEditObserver(
            [&live_observed](const IVec3& coords) { live_observed.push_back(coords); });
        std::string error;
        ASSERT_TRUE(selected.EnableSimulationTerrain(root.path, {}, error)) << error;
        const std::array<CanonicalTerrain::Key, 2> keys{{{0, 0, 0}, {1, 0, 0}}};
        ASSERT_EQ(selected.AdmitSimulationTerrain(keys), TerrainAdmission::Accepted);
        // Both edits straddle the shared seam; the second revisits already-cached slabs, so
        // the collision cache must have been told exactly which sample columns changed.
        for (const bool fill : {false, true}) {
            ASSERT_EQ(selected.EditTerrainVoxel(Vec3(17, 7, 8), 3, fill, nullptr), 2);
            ASSERT_EQ(historical.EditTerrainVoxel(Vec3(17, 7, 8), 3, fill, nullptr), 2);
            EXPECT_EQ(selected_left->sdf_data, live_left->sdf_data);
            EXPECT_EQ(selected_right->sdf_data, live_right->sdf_data);
            const auto expected =
                CaptureTerrainEditSideEffects(historical, *live_left, *live_right, live_observed);
            const auto actual = CaptureTerrainEditSideEffects(
                selected, *selected_left, *selected_right, selected_observed);
            EXPECT_GT(expected.collision_edit_revision, 0u);
            EXPECT_GT(expected.collision_sdf_samples, 0u);
            EXPECT_GT(expected.terrain_edit_revision, 0u);
            EXPECT_TRUE(actual == expected)
                << "collision revision " << actual.collision_edit_revision << " vs "
                << expected.collision_edit_revision << ", collision samples "
                << actual.collision_sdf_samples << " vs " << expected.collision_sdf_samples
                << ", terrain revision " << actual.terrain_edit_revision << " vs "
                << expected.terrain_edit_revision << ", far revision "
                << actual.far_authority_revision << " vs " << expected.far_authority_revision
                << ", observed " << actual.observed.size() << " vs " << expected.observed.size();
        }
    }
    jobs.shutdown();
}

TEST(WorldDurableResidency, CanonicalAttachmentRejectsInvalidLimitsAndUnboundedDependencies) {
    CanonicalTerrainRoot root;
    Luminumbra::WorldStreamingState disk;
    ASSERT_TRUE(disk.insert_chunk(CanonicalPlane({0, 0, 0})));
    ASSERT_TRUE(TerrainSave{}.save_world(disk, root.path));
    auto params = CanonicalParams();
    params.continental_spline.assign(257, std::array<float, 2>{0, 0});
    SHIELD_WorldSystem excessive(nullptr, nullptr, params, 42);
    std::string error;
    EXPECT_FALSE(excessive.EnableSimulationTerrain(root.path, {}, error));
    EXPECT_EQ(excessive.simulation_terrain(), nullptr);
    // Every dynamically retained biome label is bounded, including render-only content.
    for (const std::string field : {"name", "reverb", "scatter"}) {
        SCOPED_TRACE(field);
        auto biome =
            nlohmann::json{{"id", 0}, {"name", "bounded"}, {"surface", nlohmann::json::object()}};
        if (field == "name")
            biome["name"] = std::string(1025, 'x');
        else if (field == "reverb")
            biome["reverb"] = {{"preset", std::string(1025, 'x')}};
        else
            biome["vegetation"] = {{"scatter", {std::string(4097, 'x')}}};
        const auto biome_path = root.path / "biomes.json";
        {
            std::ofstream output(biome_path);
            output << nlohmann::json{{"biomes", {biome}}}.dump();
            ASSERT_TRUE(output.good());
        }
        auto biome_params = CanonicalParams();
        biome_params.biomes_enabled = true;
        biome_params.biome_table_path = biome_path.generic_string();
        SHIELD_WorldSystem bounded(nullptr, nullptr, biome_params, 42);
        ASSERT_TRUE(bounded.biomes_enabled());
        EXPECT_FALSE(bounded.EnableSimulationTerrain(root.path, {}, error));
        EXPECT_EQ(bounded.simulation_terrain(), nullptr);
    }
    SHIELD_WorldSystem world(nullptr, nullptr, CanonicalParams(), 42);
    EXPECT_FALSE(
        world.EnableSimulationTerrain(root.path, {.lattices = 0, .owned_bytes = 100000}, error));
    EXPECT_FALSE(world.EnableSimulationTerrain(root.path,
                                               {.lattices = CanonicalTerrain::kMaxLattices + 1,
                                                .owned_bytes = CanonicalTerrain::kMaxOwnedBytes},
                                               error));
    EXPECT_FALSE(world.EnableSimulationTerrain(
        root.path, {.lattices = 1, .owned_bytes = CanonicalTerrain::kMaxOwnedBytes + 1}, error));
    EXPECT_EQ(world.simulation_terrain(), nullptr);
}
