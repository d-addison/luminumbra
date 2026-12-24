#include "../fixtures/TerrainFixtureParams.h"
// Adversarial determinism-hardening gates for the E2E streaming path:
// world-streaming-state serialization + sub-hash, structure placement, and the
// far-LOD store. These hunt the bug classes the happy-path siblings
// (WorldStreamingState_test, MultiAnchorStreaming_test, StructurePlacement_test,
// FarLodStore_test) skip:
//   - ORDER INDEPENDENCE: the world hash / per-system sub-hashes must be a pure
//     function of the resident SET, not of chunk insert/iteration order. Build
//     the SAME state two different insertion orders and assert identical bytes.
//   - SERIALIZE/DESERIALIZE SYMMETRY: snapshot(state) -> load -> snapshot must be
//     byte-identical for a rich, adversarial state (negative/boundary coords,
//     zero, empty arrays, every persisted field populated distinctly).
//   - IDEMPOTENCY / DEGENERATE: empty roster -> stable empty hash no-op; re-gen
//     of a structure / far-LOD tile is byte-exact; an anchor / region on a chunk
//     seam stitches consistently.
//   - PURE-FUNCTION PLACEMENT: structure sites are a pure function of
//     (seed, salt, cell); a region's far-LOD tile shares its border samples with
//     the neighbour region; a params-hash mismatch is a clean cache miss.
//
// Determinism contract: every assertion is float/byte EXACT (EXPECT_EQ on the
// canonical strings / hashes; the underlying terrain math is the engine's
// DeterministicMath path). No wall-clock, no std::random.
//
// Namespace discipline (the #1 compile bite): WorldStreamingState/Chunk live in
// CAPITAL-L ::Luminumbra; the persistence helpers in ::Luminumbra::Persistence;
// structures + far-LOD in ::Luminumbra::World; the world system in
// Luminumbra::Systems. All aliased inside this anonymous namespace below.

#include "gtest/gtest.h"

#include "../support/PersistenceFileOps.h"
#include "../support/UniqueTempPath.h"

#include "persistence/SaveTransaction.h"
#include "persistence/WorkerBoundary.h"
#include "persistence/WorldPersistenceRoundtrip.h"
#include "persistence/WorldSaveService.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/Chunk.h"
#include "world/FarLodStore.h"
#include "world/FarWorldAuthorityProducer.h"
#include "world/GameSession.h"
#include "world/StructurePlacement.h"
#include "world/WorldStreamingState.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <future>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

namespace {

namespace fs = std::filesystem;

using Luminumbra::Chunk;
using Luminumbra::ChunkID;
using Luminumbra::ChunkSdfProvenance;
using Luminumbra::ChunkState;
using Luminumbra::IVec3;
using Luminumbra::u16;
using Luminumbra::u32;
using Luminumbra::u64;
using Luminumbra::u8;
using Luminumbra::Vec2;
using Luminumbra::Vec3;
using Luminumbra::VoxelVertex;
using Luminumbra::WorldStreamingState;

namespace Persistence = Luminumbra::Persistence;
namespace World = Luminumbra::World;

using Luminumbra::Systems::SHIELD_WorldSystem;
using Luminumbra::Systems::TerrainGenParams;

// ---------------------------------------------------------------------------
// Fixtures / helpers
// ---------------------------------------------------------------------------

// Stamp a chunk with a DISTINCT value in every persisted field so a dropped /
// wrong-width / wrong-sign field in the serializer surfaces as a roundtrip diff
// rather than hiding behind a default. `salt` is woven through every field.
void StampChunk(Chunk& chunk, u32 salt) {
    chunk.set_state(ChunkState::Ready);
    chunk.sdf_data = {-2.0f + static_cast<float>(salt), -0.5f, 0.0f, 0.25f, 1.0f};
    chunk.heightmap_data = {12.0f + static_cast<float>(salt), -13.5f, 0.0f, 14.0f};
    chunk.mesh_vertices = {
        {Vec3(0.0f, 1.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f), salt + 1u},
        {Vec3(-1.0f, 1.5f, 2.0f), Vec3(0.0f, -1.0f, 0.0f), salt + 2u},
        {Vec3(0.0f, 1.0f, -1.0f), Vec3(1.0f, 0.0f, 0.0f), salt + 3u},
    };
    chunk.mesh_indices = {0u, 1u, 2u};
    chunk.water_mesh_vertices = {
        {Vec3(0.0f, 2.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f), 5u},
        {Vec3(1.0f, 2.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f), 6u},
        {Vec3(1.0f, 2.0f, 1.0f), Vec3(0.0f, 1.0f, 0.0f), 7u},
    };
    chunk.water_mesh_indices = {0u, 1u, 2u};
    chunk.pending_mesh_vertices = chunk.mesh_vertices;
    chunk.pending_mesh_indices = chunk.mesh_indices;
    chunk.pending_water_mesh_vertices = chunk.water_mesh_vertices;
    chunk.pending_water_mesh_indices = chunk.water_mesh_indices;
    chunk.has_collision.store(true, std::memory_order_release);
    chunk.current_lod.store(static_cast<int>(salt % 3u), std::memory_order_release);
    chunk.pending_lod.store(static_cast<int>((salt + 1u) % 3u), std::memory_order_release);
    chunk.pending_mesh_ready.store(true, std::memory_order_release);
    chunk.pending_mesh_failed.store(false, std::memory_order_release);
    chunk.mesh_version.store(10u + salt, std::memory_order_release);
    chunk.water_mesh_version.store(20u + salt, std::memory_order_release);
    chunk.water_level_data = {2.25f, 2.5f, 2.75f, 3.0f};
    chunk.water_flow_data = {Vec2(0.1f, -0.2f), Vec2(0.0f, -0.1f)};
    chunk.water_sim_terrain_height = {1.0f, 1.25f, 1.5f, 1.75f};
    chunk.has_water_sim.store(true, std::memory_order_release);
    chunk.water_mesh_generated.store(true, std::memory_order_release);
    chunk.current_water_resolution.store(2, std::memory_order_release);
    chunk.is_water_sleeping.store(false, std::memory_order_release);
    chunk.max_water_delta_last_tick = 0.03125f * static_cast<float>(salt + 1u);
    chunk.ticks_below_threshold = static_cast<int>(salt);
    chunk.water_mesh_dirty_ticks = static_cast<int>(salt + 2u);
}

// A deterministic, adversarial roster: negative coords, zero, mixed signs, a
// near-boundary coordinate. Each (coords, salt) pair is stamped distinctly.
const std::vector<std::pair<IVec3, u32>>& AdversarialRoster() {
    static const std::vector<std::pair<IVec3, u32>> roster = {
        {IVec3(0, 0, 0), 0u},
        {IVec3(1, -1, 2), 1u},
        {IVec3(-2, 0, 1), 2u},
        {IVec3(-5, -7, -9), 3u},
        {IVec3(7, 3, -4), 4u},
        {IVec3(100000, -2000, -100000), 5u}, // far, in documented packing range
    };
    return roster;
}

// Build a fresh state inserting the roster in the given index order.
void BuildState(WorldStreamingState& state, const std::vector<std::size_t>& order) {
    for (std::size_t idx : order) {
        const auto& [coords, salt] = AdversarialRoster()[idx];
        auto chunk = state.get_or_create_chunk(coords);
        StampChunk(*chunk, salt);
    }
}

std::vector<std::size_t> ForwardOrder() {
    std::vector<std::size_t> order(AdversarialRoster().size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    return order;
}

std::vector<std::size_t> ReverseOrder() {
    auto order = ForwardOrder();
    std::reverse(order.begin(), order.end());
    return order;
}

// A scrambled (neither forward nor reverse) insertion order.
std::vector<std::size_t> ScrambledOrder() {
    return {3, 0, 5, 1, 4, 2};
}

TerrainGenParams FixtureParams() {
    TerrainGenParams params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_frequency = 0.005f;
    params.base_amplitude = 40.0f;
    params.height_offset = 10.0f;
    params.caves_enabled = false;
    params.island_mask_enabled = false;
    return params;
}

fs::path StructuresDir() {
    return fs::path(LUMINUMBRA_SOURCE_ROOT) / "data" / "common" / "structures";
}

World::StructureTemplatePool LoadCairn() {
    return World::LoadStructureTemplatePool(StructuresDir() / "cairn", "cairn");
}

World::StructureTemplatePool LoadRuin() {
    return World::LoadStructureTemplatePool(StructuresDir() / "ruin", "ruin");
}

struct TempSaveDir {
    explicit TempSaveDir(const std::string& tag) {
        path = Luminumbra::TestSupport::CreateUniqueTempDirectory(
            "luminumbra_streaming_hardening_" + tag + "_");
    }
    ~TempSaveDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    fs::path path;
};

constexpr int kSeed = 4242;

class OwnerReadProbe {
public:
    OwnerReadProbe() {
        state().owner = std::this_thread::get_id();
        reset();
        Persistence::detail::set_file_read_observer_for_testing(&Observe);
    }
    ~OwnerReadProbe() {
        Persistence::detail::set_file_read_observer_for_testing(nullptr);
    }
    void reset() const {
        state().reads.store(0);
        state().owner_reads.store(0);
    }
    int reads() const {
        return state().reads.load();
    }
    int owner_reads() const {
        return state().owner_reads.load();
    }

private:
    struct State {
        std::thread::id owner;
        std::atomic<int> reads{0};
        std::atomic<int> owner_reads{0};
    };
    static State& state() {
        static State probe;
        return probe;
    }
    static void Observe(const fs::path&, bool opening) {
        if (opening) {
            ++state().reads;
            if (std::this_thread::get_id() == state().owner) {
                ++state().owner_reads;
            }
        }
    }
};

} // namespace

// ===========================================================================
// 1. ORDER INDEPENDENCE — the resident SET, not the insertion ORDER, decides
//    the world hash and the per-system sub-hashes. (Factorio CRC playbook: a
//    hash that depends on container iteration order is a latent desync.)
// ===========================================================================

TEST(StreamingHardening, WorldHashIsOrderIndependent) {
    WorldStreamingState forward;
    WorldStreamingState reverse;
    BuildState(forward, ForwardOrder());
    BuildState(reverse, ReverseOrder());

    EXPECT_EQ(forward.size(), reverse.size());
    EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(forward),
              Persistence::ComputeWorldStreamingStateHash(reverse))
        << "world hash changed with chunk insertion order — it must be a pure "
           "function of the resident set";
}

TEST(StreamingHardening, WorldHashIsScrambleIndependent) {
    WorldStreamingState forward;
    WorldStreamingState scrambled;
    BuildState(forward, ForwardOrder());
    BuildState(scrambled, ScrambledOrder());
    EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(forward),
              Persistence::ComputeWorldStreamingStateHash(scrambled));
}

TEST(StreamingHardening, SnapshotBytesAreOrderIndependent) {
    WorldStreamingState forward;
    WorldStreamingState reverse;
    BuildState(forward, ForwardOrder());
    BuildState(reverse, ReverseOrder());
    // The canonical snapshot string itself (not just its hash) must be identical.
    EXPECT_EQ(Persistence::SerializeWorldStreamingStateSnapshotJson(forward),
              Persistence::SerializeWorldStreamingStateSnapshotJson(reverse));
}

TEST(StreamingHardening, EverySubHashIsOrderIndependent) {
    WorldStreamingState forward;
    WorldStreamingState reverse;
    BuildState(forward, ForwardOrder());
    BuildState(reverse, ReverseOrder());

    const auto a = Persistence::ComputeWorldStreamingStateSubHashes(forward);
    const auto b = Persistence::ComputeWorldStreamingStateSubHashes(reverse);
    EXPECT_EQ(a.terrain, b.terrain) << "terrain sub-hash depends on insertion order";
    EXPECT_EQ(a.mesh, b.mesh) << "mesh sub-hash depends on insertion order";
    EXPECT_EQ(a.water, b.water) << "water sub-hash depends on insertion order";
}

TEST(StreamingHardening, SubHashesAreNonEmptyAndDistinctAcrossSubsystems) {
    WorldStreamingState state;
    BuildState(state, ForwardOrder());
    const auto sub = Persistence::ComputeWorldStreamingStateSubHashes(state);
    EXPECT_FALSE(sub.terrain.empty());
    EXPECT_FALSE(sub.mesh.empty());
    EXPECT_FALSE(sub.water.empty());
    // The three subsystem projections carry different field sets, so for a rich
    // populated state they must not collapse to the same checksum.
    EXPECT_NE(sub.terrain, sub.mesh);
    EXPECT_NE(sub.terrain, sub.water);
    EXPECT_NE(sub.mesh, sub.water);
}

// erase-then-reinsert yields the same resident set => the same hash (the
// container has a different internal layout afterwards).
TEST(StreamingHardening, EraseReinsertConvergesToSameHash) {
    WorldStreamingState state;
    BuildState(state, ForwardOrder());
    const std::string before = Persistence::ComputeWorldStreamingStateHash(state);

    // Evict one chunk and put an identically-stamped one back.
    const auto& [coords, salt] = AdversarialRoster()[2];
    ASSERT_TRUE(state.contains_chunk(coords));
    ASSERT_TRUE(state.erase_chunk(coords));
    EXPECT_NE(Persistence::ComputeWorldStreamingStateHash(state), before)
        << "removing a chunk must change the world hash";
    auto chunk = state.get_or_create_chunk(coords);
    StampChunk(*chunk, salt);

    EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(state), before)
        << "restoring the identical resident set must restore the identical hash";
}

// ===========================================================================
// 2. SERIALIZE / DESERIALIZE SYMMETRY — encode(x) -> decode -> encode is byte
//    exact for an adversarial, fully-populated state. A field written but not
//    read (or read at the wrong width/sign) shows up as a snapshot diff here.
// ===========================================================================

TEST(StreamingHardening, SnapshotRoundTripIsByteExact) {
    WorldStreamingState before;
    BuildState(before, ScrambledOrder());
    const std::string before_json = Persistence::SerializeWorldStreamingStateSnapshotJson(before);

    WorldStreamingState after;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(before_json, after, errors))
        << (errors.empty() ? "" : errors.front());
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(before.size(), after.size());

    const std::string after_json = Persistence::SerializeWorldStreamingStateSnapshotJson(after);
    EXPECT_EQ(before_json, after_json)
        << "snapshot -> load -> snapshot diverged: a persisted field is dropped "
           "or read with the wrong width/sign";
}

TEST(StreamingHardening, RoundTripPreservesWorldHashAndAllSubHashes) {
    WorldStreamingState before;
    BuildState(before, ForwardOrder());
    const std::string before_json = Persistence::SerializeWorldStreamingStateSnapshotJson(before);

    WorldStreamingState after;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(before_json, after, errors));

    EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(before),
              Persistence::ComputeWorldStreamingStateHash(after));
    const auto sa = Persistence::ComputeWorldStreamingStateSubHashes(before);
    const auto sb = Persistence::ComputeWorldStreamingStateSubHashes(after);
    EXPECT_EQ(sa.terrain, sb.terrain);
    EXPECT_EQ(sa.mesh, sb.mesh);
    EXPECT_EQ(sa.water, sb.water);
}

TEST(StreamingHardening, RoundTripPreservesEveryChunkIdentity) {
    WorldStreamingState before;
    BuildState(before, ForwardOrder());
    const std::string json = Persistence::SerializeWorldStreamingStateSnapshotJson(before);

    WorldStreamingState after;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(json, after, errors));

    for (const auto& [coords, salt] : AdversarialRoster()) {
        (void)salt;
        const ChunkID id = Chunk::calculate_id(coords);
        EXPECT_TRUE(after.contains_chunk(id))
            << "chunk id " << id << " from coords (" << coords.x << "," << coords.y << ","
            << coords.z << ") lost across roundtrip";
    }
}

// Re-serializing the SAME state twice (no mutation) is byte-identical: the
// serializer has no hidden run-to-run state.
TEST(StreamingHardening, RepeatedSerializeIsStable) {
    WorldStreamingState state;
    BuildState(state, ScrambledOrder());
    const std::string first = Persistence::SerializeWorldStreamingStateSnapshotJson(state);
    const std::string second = Persistence::SerializeWorldStreamingStateSnapshotJson(state);
    EXPECT_EQ(first, second);
}

// A chunk holding empty vectors / negative coords / zeroed scalars must round
// trip — empty arrays are a classic "read count != written count" trap.
TEST(StreamingHardening, EmptyArrayChunkRoundTripsExactly) {
    WorldStreamingState before;
    auto chunk = before.get_or_create_chunk(IVec3(-13, 0, 41));
    chunk->set_state(ChunkState::Idle);
    // Leave every vector empty and every scalar at its default; only flip a few
    // boundary values.
    chunk->current_lod.store(-1, std::memory_order_release);
    chunk->pending_lod.store(-1, std::memory_order_release);
    chunk->mesh_version.store(0u, std::memory_order_release);
    chunk->max_water_delta_last_tick = 0.0f;

    const std::string before_json = Persistence::SerializeWorldStreamingStateSnapshotJson(before);
    WorldStreamingState after;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(before_json, after, errors));
    EXPECT_EQ(before_json, Persistence::SerializeWorldStreamingStateSnapshotJson(after));
}

// ===========================================================================
// 3. DEGENERATE / EMPTY — empty roster is a stable no-op; single entity works.
// ===========================================================================

TEST(StreamingHardening, EmptyStateHashIsStableNoOp) {
    WorldStreamingState a;
    WorldStreamingState b;
    EXPECT_TRUE(a.empty());
    // Two independently-constructed empty states hash identically and stably.
    EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(a),
              Persistence::ComputeWorldStreamingStateHash(b));
    EXPECT_EQ(Persistence::ComputeWorldStreamingStateHash(a),
              Persistence::ComputeWorldStreamingStateHash(a));

    const auto sub = Persistence::ComputeWorldStreamingStateSubHashes(a);
    EXPECT_FALSE(sub.terrain.empty()); // empty SECTION still hashes (chunk_count 0)
    EXPECT_FALSE(sub.mesh.empty());
    EXPECT_FALSE(sub.water.empty());
}

TEST(StreamingHardening, EmptyStateRoundTripsToEmpty) {
    WorldStreamingState before;
    const std::string json = Persistence::SerializeWorldStreamingStateSnapshotJson(before);
    WorldStreamingState after;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(json, after, errors));
    EXPECT_TRUE(after.empty());
    EXPECT_EQ(json, Persistence::SerializeWorldStreamingStateSnapshotJson(after));
}

TEST(StreamingHardening, SingleChunkStateRoundTrips) {
    WorldStreamingState before;
    auto chunk = before.get_or_create_chunk(IVec3(0, 0, 0));
    StampChunk(*chunk, 9u);
    const std::string json = Persistence::SerializeWorldStreamingStateSnapshotJson(before);
    WorldStreamingState after;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(json, after, errors));
    EXPECT_EQ(after.size(), 1u);
    EXPECT_EQ(json, Persistence::SerializeWorldStreamingStateSnapshotJson(after));
}

// ===========================================================================
// 4. STRUCTURE PLACEMENT — sites are a PURE FUNCTION of (seed, salt, cell);
//    enumeration is deterministic; assembly re-gen is byte-exact; a structure's
//    voxel set is independent of WHEN it is assembled.
// ===========================================================================

TEST(StreamingHardening, SiteInCellIsPureFunctionOfSeedAndCell) {
    const auto cairn = LoadCairn();
    ASSERT_TRUE(cairn.ok());
    for (int cz = -4; cz <= 4; ++cz) {
        for (int cx = -4; cx <= 4; ++cx) {
            const auto a = World::SiteInCell(cairn, kSeed, cx, cz);
            const auto b = World::SiteInCell(cairn, kSeed, cx, cz);
            ASSERT_EQ(a.has_value(), b.has_value()) << "cell " << cx << "," << cz;
            if (a && b) {
                EXPECT_EQ(a->origin, b->origin);
                EXPECT_EQ(a->site_seed, b->site_seed);
                EXPECT_EQ(a->type, b->type);
            }
        }
    }
}

TEST(StreamingHardening, SitesInAreaIsDeterministicAndOrderStable) {
    const auto cairn = LoadCairn();
    ASSERT_TRUE(cairn.ok());
    const auto first = World::SitesInArea(cairn, kSeed, -300, -300, 700, 700);
    const auto second = World::SitesInArea(cairn, kSeed, -300, -300, 700, 700);
    ASSERT_EQ(first.size(), second.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        EXPECT_EQ(first[i].origin, second[i].origin) << "site " << i;
        EXPECT_EQ(first[i].site_seed, second[i].site_seed);
    }
}

// The per-cell query and the area enumeration must AGREE: every site that
// SiteInCell reports for a cell inside the window must appear in SitesInArea
// (no double-count, no drop). This is the placement analogue of the
// multi-anchor "union/dedup must not double-count or drop" hazard.
TEST(StreamingHardening, SitesInAreaMatchesPerCellEnumeration) {
    const auto cairn = LoadCairn();
    ASSERT_TRUE(cairn.ok());
    const int min_x = -200, min_z = -200, max_x = 600, max_z = 600;
    const auto area = World::SitesInArea(cairn, kSeed, min_x, min_z, max_x, max_z);

    // Reference: brute-force every cell whose origin could land in the window.
    std::set<std::tuple<int, int, int>> reference;
    const int span = cairn.spacing;
    const int cmin_x = (min_x - span) / span - 1;
    const int cmax_x = (max_x + span) / span + 1;
    const int cmin_z = (min_z - span) / span - 1;
    const int cmax_z = (max_z + span) / span + 1;
    for (int cz = cmin_z; cz <= cmax_z; ++cz) {
        for (int cx = cmin_x; cx <= cmax_x; ++cx) {
            if (auto s = World::SiteInCell(cairn, kSeed, cx, cz)) {
                if (s->origin.x >= min_x && s->origin.x < max_x && s->origin.z >= min_z &&
                    s->origin.z < max_z) {
                    reference.emplace(s->origin.x, s->origin.y, s->origin.z);
                }
            }
        }
    }
    std::set<std::tuple<int, int, int>> seen;
    for (const auto& s : area) {
        // No duplicate sites in the enumeration.
        const auto key = std::make_tuple(s.origin.x, s.origin.y, s.origin.z);
        EXPECT_TRUE(seen.insert(key).second) << "SitesInArea returned a duplicate site";
    }
    EXPECT_EQ(seen, reference) << "SitesInArea disagrees with the per-cell SiteInCell enumeration "
                                  "(a shared/edge cell was double-counted or dropped)";
}

TEST(StreamingHardening, SitesInAreaRespectsHalfOpenBounds) {
    const auto cairn = LoadCairn();
    ASSERT_TRUE(cairn.ok());
    const int min_x = -200, min_z = -200, max_x = 600, max_z = 600;
    const auto sites = World::SitesInArea(cairn, kSeed, min_x, min_z, max_x, max_z);
    for (const auto& s : sites) {
        EXPECT_GE(s.origin.x, min_x);
        EXPECT_LT(s.origin.x, max_x);
        EXPECT_GE(s.origin.z, min_z);
        EXPECT_LT(s.origin.z, max_z);
    }
}

TEST(StreamingHardening, AssembledVoxelsAreByteExactOnRegen) {
    const auto cairn = LoadCairn();
    ASSERT_TRUE(cairn.ok());
    World::StructureSite site;
    site.type = "cairn";
    site.origin = IVec3(0, 0, 0);
    site.site_seed = 0xABCDEF0123456789ull;

    const auto a = World::AssembleStructure(cairn, site);
    const auto b = World::AssembleStructure(cairn, site);
    ASSERT_FALSE(a.empty());
    ASSERT_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        EXPECT_EQ(a[i].position, b[i].position) << "voxel " << i;
        EXPECT_EQ(a[i].material, b[i].material) << "voxel " << i;
    }
    EXPECT_EQ(World::ComputeAssembledVoxelHash(a), World::ComputeAssembledVoxelHash(b));
}

// The assembled-voxel hash must be order-independent: it canonicalizes
// (sorts by position then material) before hashing, so a permuted input set
// hashes identically. Guards against an order-dependent assembly digest.
TEST(StreamingHardening, AssembledVoxelHashIsCanonicalOrderIndependent) {
    const auto ruin = LoadRuin();
    ASSERT_TRUE(ruin.ok());
    World::StructureSite site;
    site.type = "ruin";
    site.origin = IVec3(100, 32, -50);
    site.site_seed = 0x1234567890ABCDEFull;

    auto voxels = World::AssembleStructure(ruin, site);
    ASSERT_GT(voxels.size(), 1u);
    const u64 ordered = World::ComputeAssembledVoxelHash(voxels);

    std::reverse(voxels.begin(), voxels.end());
    EXPECT_EQ(World::ComputeAssembledVoxelHash(voxels), ordered)
        << "assembled-voxel hash depends on voxel order — it must canonicalize first";
}

// Translation invariance of the SHAPE: assembling the same structure at a
// different origin shifts every voxel by exactly that origin delta (a structure
// straddling a chunk seam must not deform with position).
TEST(StreamingHardening, AssemblyIsPureTranslationOfShape) {
    const auto cairn = LoadCairn();
    ASSERT_TRUE(cairn.ok());
    World::StructureSite at_origin;
    at_origin.type = "cairn";
    at_origin.origin = IVec3(0, 0, 0);
    at_origin.site_seed = 0x55AA55AA55AA55AAull;

    World::StructureSite shifted = at_origin;
    const IVec3 delta(48, 7, -129); // off-grid + crosses a 16 m chunk seam
    shifted.origin = delta;

    const auto base = World::AssembleStructure(cairn, at_origin);
    const auto moved = World::AssembleStructure(cairn, shifted);
    ASSERT_FALSE(base.empty());
    ASSERT_EQ(base.size(), moved.size());
    for (std::size_t i = 0; i < base.size(); ++i) {
        EXPECT_EQ(moved[i].position, base[i].position + delta) << "voxel " << i;
        EXPECT_EQ(moved[i].material, base[i].material) << "voxel " << i;
    }
}

TEST(StreamingHardening, LocateNearestMatchesBruteForce) {
    const auto ruin = LoadRuin();
    ASSERT_TRUE(ruin.ok());
    const int near_x = 500, near_z = -300, radius = 2;
    const auto located = World::LocateNearestSite(ruin, kSeed, near_x, near_z, radius);

    const int cx = near_x >= 0 ? near_x / ruin.spacing : (near_x - ruin.spacing + 1) / ruin.spacing;
    const int cz = near_z >= 0 ? near_z / ruin.spacing : (near_z - ruin.spacing + 1) / ruin.spacing;
    std::optional<World::StructureSite> best;
    long long best_d2 = -1;
    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            if (auto s = World::SiteInCell(ruin, kSeed, cx + dx, cz + dz)) {
                const long long ex = static_cast<long long>(s->origin.x) - near_x;
                const long long ez = static_cast<long long>(s->origin.z) - near_z;
                const long long d2 = ex * ex + ez * ez;
                if (best_d2 < 0 || d2 < best_d2) {
                    best_d2 = d2;
                    best = s;
                }
            }
        }
    }
    ASSERT_EQ(located.has_value(), best.has_value());
    if (located && best) {
        EXPECT_EQ(located->origin, best->origin);
    }
}

// ===========================================================================
// 5. FAR-LOD STORE — quantization roundtrip, tile-hash determinism, the
//    shared-border seam contract, persistence roundtrip, and the
//    params-hash-mismatch cache-miss contract.
// ===========================================================================

TEST(StreamingHardening, HeightQuantizationRoundTripsAtBoundaries) {
    using namespace World;
    // Exact representable extremes: min and max-1-step round trip to themselves.
    EXPECT_EQ(QuantizeFarLodHeight(kFarLodHeightQuantMin), 0u);
    EXPECT_FLOAT_EQ(DequantizeFarLodHeight(0u), kFarLodHeightQuantMin);
    // The max representable height (header: +2047.9375 m) maps to 65535.
    const float max_height = kFarLodHeightQuantMin + 65535.0f / kFarLodHeightQuantScale;
    EXPECT_EQ(QuantizeFarLodHeight(max_height), 65535u);
    EXPECT_FLOAT_EQ(DequantizeFarLodHeight(65535u), max_height);
    // Out-of-domain heights CLAMP (do not wrap).
    EXPECT_EQ(QuantizeFarLodHeight(-1.0e6f), 0u);
    EXPECT_EQ(QuantizeFarLodHeight(1.0e6f), 65535u);
    // Every quantized step round-trips within half a step.
    for (float h : {-300.0f, -1.25f, 0.0f, 0.0625f, 17.5f, 950.0f}) {
        EXPECT_NEAR(
            DequantizeFarLodHeight(QuantizeFarLodHeight(h)), h, 0.5f / kFarLodHeightQuantScale);
    }
}

TEST(StreamingHardening, FarLodSnapshotOwnsBytesAndRejectsStaleLiveData) {
    const TerrainGenParams params = FixtureParams();
    SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    const std::size_t full_lattice = static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_X + 1) *
                                     static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_Y + 1) *
                                     static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_Z + 1);
    chunk->sdf_data.assign(full_lattice, -1.0f);
    chunk->material_data.assign(full_lattice, 7u);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));

    const auto captured = world.capture_far_lod_sdf_snapshot(0, 0);
    ASSERT_TRUE(captured);
    ASSERT_EQ(captured->entries.size(), 1u);
    const auto& entry = captured->entries.front();
    EXPECT_EQ(entry.payload->sdf_data.front(), -1.0f);
    EXPECT_EQ(entry.payload->material_data.front(), 7u);
    EXPECT_TRUE(world.is_far_lod_sdf_snapshot_current(*captured));

    // The worker's copy is independent from the mutable live lattice. The
    // revision/provenance check rejects a subsequently changed live chunk.
    chunk->sdf_data.front() = 3.0f;
    chunk->material_data.front() = 2u;
    chunk->mark_voxel_data_dirty();
    EXPECT_EQ(entry.payload->sdf_data.front(), -1.0f);
    EXPECT_EQ(entry.payload->material_data.front(), 7u);
    EXPECT_FALSE(world.is_far_lod_sdf_snapshot_current(*captured));
}

TEST(StreamingHardening, FarLodOwnerPathsNeverLoadDiskOnlyAuthority) {
    SHIELD_WorldSystem world(nullptr, nullptr, FixtureParams(), kSeed);
    world.set_durable_residency(true);
    int reads = 0;
    int faults = 0;
    world.set_durable_chunk_loader(
        [&](const IVec3&) -> std::shared_ptr<Chunk> {
            ++reads;
            throw std::runtime_error("unreadable authority");
        },
        [&](const std::string&) { ++faults; });
    world.remember_durable_chunks({{0, 0, 0}, {1000, 0, 1000}});
    const auto captured = world.capture_far_lod_sdf_snapshot(0, 0);
    ASSERT_TRUE(captured);
    EXPECT_TRUE(captured->entries.empty());
    auto evicted = *captured;
    evicted.entries.push_back({.coords = {0, 0, 0},
                               .provenance = ChunkSdfProvenance::LoadedOrEdited,
                               .voxel_revision = 1,
                               .authority_durable = true,
                               .payload = {}});
    EXPECT_TRUE(world.is_far_lod_sdf_snapshot_current(evicted));
    EXPECT_EQ(reads, 0);
    EXPECT_EQ(faults, 0);
    world.notify_far_lod_authority_durable({0, 0, 0});
    EXPECT_FALSE(world.is_far_lod_sdf_snapshot_current(evicted));
    EXPECT_EQ(reads, 0);
}

TEST(StreamingHardening, DurableLoaderRunsOffOwnerForEveryRestorationEntry) {
    const auto owner = std::this_thread::get_id();
    for (const int workers : {1, 2}) {
        for (const int entry : {0, 1, 2, 3, 4, 5}) {
            SCOPED_TRACE(workers);
            SCOPED_TRACE(entry);
            Luminumbra::JobSystem jobs;
            jobs.startup(static_cast<std::size_t>(workers));
            auto params = FixtureParams();
            params.base_amplitude = 0.0f;
            params.height_offset = 8.0f;
            SHIELD_WorldSystem world(&jobs, nullptr, params, kSeed);
            world.set_durable_residency(true);
            world.debug_set_streaming_radius_cap(1);
            const IVec3 coords(0, 0, 0);
            world.remember_durable_chunks({coords});
            int reads = 0;
            int owner_reads = 0;
            std::string fault;
            world.set_durable_chunk_loader(
                [&](const IVec3& requested) {
                    ++reads;
                    owner_reads += std::this_thread::get_id() == owner ? 1 : 0;
                    auto chunk = std::make_shared<Chunk>(requested);
                    chunk->sdf_data.assign(17u * 17u * 17u, -4.0f);
                    chunk->mark_voxel_data_dirty();
                    return chunk;
                },
                [&](std::string error) { fault = std::move(error); });
            if (entry == 0) {
                EXPECT_TRUE(world.find_authoritative_chunk(coords));
                EXPECT_FALSE(world.find_streamed_chunk(coords));
            } else if (entry == 1) {
                EXPECT_TRUE(world.restore_authoritative_chunk(coords));
                EXPECT_TRUE(world.restore_authoritative_chunk(coords));
            } else if (entry == 2) {
                world.dispatch_generation_jobs(std::vector<IVec3>{coords});
                world.wait_for_streaming_jobs();
            } else if (entry == 3) {
                EXPECT_TRUE(world.PrepareTerrainVoxelEdit(Vec3(8.0f), 1.0f));
            } else if (entry == 4) {
                EXPECT_EQ(world.EditTerrainVoxel(Vec3(8.0f), 1.0f, false, nullptr), 1);
            } else {
                entt::registry registry;
                for (int step = 1; step <= 4; ++step) {
                    SCOPED_TRACE(step);
                    world.update(registry, Vec3(8.0f), nullptr);
                    EXPECT_EQ(world.get_last_streaming_budget_stats().update_interval_frames, 4);
                    EXPECT_EQ(reads, 1);
                    EXPECT_TRUE(world.find_streamed_chunk(coords));
                }
            }
            EXPECT_EQ(reads, 1);
            EXPECT_EQ(owner_reads, 0);
            EXPECT_TRUE(fault.empty());
            if (entry != 0) {
                const auto restored = world.find_streamed_chunk(coords);
                ASSERT_TRUE(restored);
                EXPECT_EQ(restored->sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
            }
        }
    }
}

TEST(StreamingHardening, DurableWorkerRefusalsPublishFailStopOnOwner) {
    const auto owner = std::this_thread::get_id();
    for (const bool update_entry : {false, true}) {
        SCOPED_TRACE(update_entry);
        for (const int failure : {0, 1, 2, 3, 4, 5}) {
            SCOPED_TRACE(failure);
            Luminumbra::JobSystem jobs;
            jobs.startup(1);
            auto params = FixtureParams();
            params.base_amplitude = 0.0f;
            params.height_offset = 8.0f;
            SHIELD_WorldSystem world(&jobs, nullptr, params, kSeed);
            world.debug_set_streaming_radius_cap(1);
            world.set_durable_residency(true);
            const IVec3 coords(0, 0, 0);
            world.remember_durable_chunks({coords});
            int reads = 0;
            int owner_reads = 0;
            int faults = 0;
            std::thread::id fault_thread;
            world.set_durable_chunk_loader(
                [&](const IVec3& requested) -> std::shared_ptr<Chunk> {
                    ++reads;
                    owner_reads += std::this_thread::get_id() == owner ? 1 : 0;
                    if (failure == 0) {
                        throw std::runtime_error("unreadable or partial region");
                    }
                    if (failure == 1) {
                        return nullptr;
                    }
                    auto chunk = std::make_shared<Chunk>(failure == 2 ? IVec3(1, 0, 0) : requested);
                    if (failure != 3) {
                        chunk->heightmap_data = {1.0f};
                    }
                    return chunk;
                },
                [&](const std::string&) {
                    ++faults;
                    fault_thread = std::this_thread::get_id();
                });
            if (failure == 4) {
                jobs.shutdown();
            }
            if (failure == 5) {
                world.set_durable_chunk_loader({}, [&](const std::string&) {
                    ++faults;
                    fault_thread = std::this_thread::get_id();
                });
            }
            if (update_entry) {
                entt::registry registry;
                for (int step = 1; step <= 4; ++step) {
                    SCOPED_TRACE(step);
                    world.update(registry, Vec3(8.0f), nullptr);
                    EXPECT_EQ(world.get_last_streaming_budget_stats().update_interval_frames, 4);
                    EXPECT_EQ(reads, failure >= 4 ? 0 : 1);
                    EXPECT_EQ(faults, 1);
                }
                EXPECT_EQ(reads, failure >= 4 ? 0 : 1);
                EXPECT_EQ(faults, 1);
                EXPECT_EQ(fault_thread, owner);
            }
            EXPECT_TRUE(world.restore_authoritative_chunk(coords));
            EXPECT_FALSE(world.find_streamed_chunk(coords));
            EXPECT_FALSE(world.find_authoritative_chunk(coords));
            world.dispatch_generation_jobs(std::vector<IVec3>{coords});
            EXPECT_FALSE(world.find_streamed_chunk(coords));
            EXPECT_EQ(reads, failure >= 4 ? 0 : 1);
            EXPECT_EQ(owner_reads, 0);
            EXPECT_EQ(faults, 1);
            EXPECT_EQ(fault_thread, owner);
        }
    }
}

TEST(StreamingHardening, DurableActivationRetainsFourUpdateCadenceFromStartup) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto params = FixtureParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 8.0f;
    SHIELD_WorldSystem world(&jobs, nullptr, params, kSeed);
    world.set_durable_residency(true);
    world.debug_set_streaming_radius_cap(1);
    world.remember_durable_chunks({{0, 0, 0}, {10, 0, 10}});
    int reads = 0;
    world.set_durable_chunk_loader(
        [&](const IVec3& coords) {
            ++reads;
            auto chunk = std::make_shared<Chunk>(coords);
            chunk->sdf_data.assign(17u * 17u * 17u, -4.0f);
            chunk->mark_voxel_data_dirty();
            return chunk;
        },
        {});
    entt::registry registry;
    world.update(registry, std::vector<Vec3>{}, nullptr);
    EXPECT_EQ(reads, 0);
    EXPECT_FALSE(world.find_streamed_chunk({0, 0, 0}));
    for (int step = 2; step <= 4; ++step) {
        SCOPED_TRACE(step);
        world.update(registry, Vec3(8.0f), nullptr);
        EXPECT_EQ(world.get_last_streaming_budget_stats().update_interval_frames, 4);
        // The empty first update keeps the first-update restoration pending for the first
        // anchored update; the interval cadence still lands on update 4.
        EXPECT_EQ(reads, 1);
        EXPECT_TRUE(world.find_streamed_chunk({0, 0, 0}));
    }
    for (int step = 1; step <= 4; ++step) {
        SCOPED_TRACE(step);
        world.update(registry, Vec3(168.0f, 8.0f, 168.0f), nullptr);
        EXPECT_EQ(reads, step == 4 ? 2 : 1);
        EXPECT_EQ(static_cast<bool>(world.find_streamed_chunk({10, 0, 10})), step == 4);
    }
}

TEST(StreamingHardening, WorkerBoundaryCompletesWithEveryCpuWorkerBlocked) {
    Luminumbra::JobSystem jobs;
    jobs.startup(2);
    std::latch started(2);
    std::latch release(1);
    std::atomic<int> cpu_completed{0};
    const auto block_cpu = [&] {
        started.count_down();
        release.wait();
        ++cpu_completed;
    };
    jobs.dispatch(block_cpu, Luminumbra::JobPriority::High);
    jobs.dispatch(block_cpu, Luminumbra::JobPriority::Normal);
    started.wait();
    bool ran = false;
    Luminumbra::RunWorkerBoundary(&jobs, "saturated-cpu-read", [&] {
        EXPECT_TRUE(jobs.io_executor().is_current_worker());
        EXPECT_FALSE(jobs.is_current_worker());
        EXPECT_EQ(cpu_completed.load(), 0);
        ran = true;
    });
    EXPECT_TRUE(ran);
    EXPECT_EQ(cpu_completed.load(), 0);
    release.count_down();
    jobs.shutdown();
    EXPECT_EQ(cpu_completed.load(), 2);
}

TEST(StreamingHardening, IoExecutorBoundsAdmissionDrainsAndRestarts) {
    for (const std::uint64_t seed : {0u, 17u}) {
        SCOPED_TRACE(seed);
        Luminumbra::IoExecutor executor;
        const auto increment = +[](void* payload) {
            ++*static_cast<std::atomic<int>*>(payload);
        };
        auto count = std::make_shared<std::atomic<int>>(0);
        EXPECT_FALSE(executor.dispatch(increment, count, "stopped"));
        EXPECT_FALSE(executor.try_dispatch(increment, count, "stopped"));
        executor.shutdown();
        executor.startup(seed);
        executor.startup(seed);
        EXPECT_FALSE(executor.is_current_worker());
        EXPECT_FALSE(executor.dispatch(nullptr, {}, "invalid"));
        EXPECT_FALSE(executor.try_dispatch(nullptr, {}, "invalid"));
        struct Blockers {
            std::latch started{Luminumbra::IoExecutor::kWorkerCount};
            std::latch release{1};
        };
        const auto blockers = std::make_shared<Blockers>();
        for (std::size_t index = 0; index < Luminumbra::IoExecutor::kWorkerCount; ++index) {
            ASSERT_TRUE(executor.try_dispatch(
                +[](void* payload) {
                    auto& state = *static_cast<Blockers*>(payload);
                    state.started.count_down();
                    state.release.wait();
                },
                blockers,
                "block-io"));
        }
        blockers->started.wait();
        for (std::size_t index = 0; index < Luminumbra::IoExecutor::kQueueCapacity; ++index) {
            EXPECT_TRUE(executor.try_dispatch(increment, count, "queued"));
        }
        EXPECT_FALSE(executor.try_dispatch(increment, count, "full"));
        EXPECT_EQ(count->load(), 0);
        std::promise<void> submitting;
        auto submitted = submitting.get_future();
        std::thread sender([&] {
            submitting.set_value();
            EXPECT_TRUE(executor.dispatch(increment, count, "backpressure"));
        });
        submitted.get();
        blockers->release.count_down();
        sender.join();
        executor.shutdown();
        EXPECT_EQ(count->load(), static_cast<int>(Luminumbra::IoExecutor::kQueueCapacity + 1));
        EXPECT_FALSE(executor.dispatch(increment, count, "closed"));
        EXPECT_FALSE(executor.try_dispatch(increment, count, "closed"));
        const std::weak_ptr<std::atomic<int>> released = count;
        count.reset();
        EXPECT_TRUE(released.expired());
        executor.startup(seed);
        auto restarted = std::make_shared<std::atomic<int>>(0);
        EXPECT_TRUE(
            executor.dispatch(+[](void*) { throw std::runtime_error("storage"); }, {}, "throwing"));
        EXPECT_TRUE(executor.dispatch(+[](void*) { throw 1; }, {}, "unknown-exception"));
        EXPECT_TRUE(executor.dispatch(increment, restarted, "restarted"));
        executor.shutdown();
        EXPECT_EQ(restarted->load(), 1);
    }
}

TEST(StreamingHardening, IoExecutorPrioritizesCoverageAndBoundsRefreshBypasses) {
    using Executor = Luminumbra::IoExecutor;
    using Priority = Executor::Priority;
    struct Gate {
        std::latch entered{1};
        std::latch release{1};
    };
    const auto block = +[](void* data) {
        auto& gate = *static_cast<Gate*>(data);
        gate.entered.count_down();
        gate.release.wait();
    };
    Executor io;
    io.startup();
    auto first = std::make_shared<Gate>();
    auto second = std::make_shared<Gate>();
    ASSERT_TRUE(io.try_dispatch(block, first, "first"));
    if (!io.try_dispatch(block, second, "second")) {
        first->release.count_down();
        FAIL() << "Second worker gate was refused";
    }
    first->entered.wait();
    second->entered.wait();

    // Leave exactly one worker free to observe dequeue order. Two workers
    // could finish in the opposite order even with correct priority selection.
    struct Trace {
        std::array<int, 8> order{};
        std::atomic<std::size_t> next{0};
        std::promise<void> done;
    } trace;
    struct Item {
        Trace& trace;
        int id;
    };
    const auto enqueue = [&](int id, Priority priority) {
        EXPECT_TRUE(io.try_dispatch(
            +[](void* data) {
                auto& item = *static_cast<Item*>(data);
                const auto slot = item.trace.next.fetch_add(1);
                item.trace.order.at(slot) = item.id;
                if (slot + 1 == item.trace.order.size())
                    item.trace.done.set_value();
            },
            std::make_shared<Item>(Item{trace, id}),
            "priority",
            priority));
    };
    enqueue(1, Priority::Refresh);
    enqueue(2, Priority::Coverage);
    enqueue(3, Priority::Blocking);
    enqueue(4, Priority::Coverage);
    enqueue(5, Priority::Blocking);
    enqueue(6, Priority::Coverage);
    enqueue(7, Priority::Refresh);
    enqueue(8, Priority::Coverage);
    first->release.count_down();
    EXPECT_EQ(trace.done.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    second->release.count_down();
    io.shutdown();
    EXPECT_EQ(trace.order, (std::array{3, 5, 2, 4, 1, 6, 8, 7}));
}

TEST(StreamingHardening, IoExecutorShutdownRefusesBlockedSubmittersAndDrainsAcceptedWork) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto& executor = jobs.io_executor();
    struct Blockers {
        explicit Blockers(Luminumbra::JobSystem& pool)
            : jobs(pool) {}
        Luminumbra::JobSystem& jobs;
        std::latch started{Luminumbra::IoExecutor::kWorkerCount};
        std::latch release{1};
        std::atomic<int> nested_completed{0};
    };
    const auto blockers = std::make_shared<Blockers>(jobs);
    for (std::size_t index = 0; index < Luminumbra::IoExecutor::kWorkerCount; ++index) {
        ASSERT_TRUE(executor.try_dispatch(
            +[](void* payload) {
                auto& state = *static_cast<Blockers*>(payload);
                state.started.count_down();
                state.release.wait();
                const auto worker = std::this_thread::get_id();
                Luminumbra::RunWorkerBoundary(&state.jobs, "draining-inline", [&] {
                    EXPECT_EQ(std::this_thread::get_id(), worker);
                    ++state.nested_completed;
                });
            },
            blockers,
            "drain-blocker"));
    }
    blockers->started.wait();
    auto count = std::make_shared<std::atomic<int>>(0);
    const auto increment = +[](void* payload) {
        ++*static_cast<std::atomic<int>*>(payload);
    };
    for (std::size_t index = 0; index < Luminumbra::IoExecutor::kQueueCapacity; ++index) {
        EXPECT_TRUE(executor.try_dispatch(increment, count, "accepted"));
    }
    std::promise<bool> admission;
    auto admitted = admission.get_future();
    std::thread sender(
        [&] { admission.set_value(executor.dispatch(increment, count, "closed-backpressure")); });
    std::thread closer([&] { jobs.shutdown(); });
    // With both workers held and the queue full, only closure can wake admission.
    EXPECT_FALSE(admitted.get());
    EXPECT_EQ(count->load(), 0);
    blockers->release.count_down();
    sender.join();
    closer.join();
    EXPECT_EQ(count->load(), static_cast<int>(Luminumbra::IoExecutor::kQueueCapacity));
    EXPECT_EQ(blockers->nested_completed.load(),
              static_cast<int>(Luminumbra::IoExecutor::kWorkerCount));
}

TEST(StreamingHardening, WorkerBoundaryRunsInlineInsideIoExecutorAndRefusesStoppedLane) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::RunWorkerBoundary(&jobs, "io-outer", [&] {
        const auto worker = std::this_thread::get_id();
        EXPECT_TRUE(jobs.io_executor().is_current_worker());
        Luminumbra::RunWorkerBoundary(
            &jobs, "io-inner", [&] { EXPECT_EQ(std::this_thread::get_id(), worker); });
        EXPECT_THROW(Luminumbra::RunWorkerBoundary(
                         &jobs, "io-throw", [] { throw std::runtime_error("read"); }),
                     std::runtime_error);
    });
    jobs.io_executor().shutdown();
    bool ran = false;
    EXPECT_THROW(Luminumbra::RunWorkerBoundary(&jobs, "io-stopped", [&] { ran = true; }),
                 Luminumbra::WorkerBoundaryUnavailable);
    EXPECT_FALSE(ran);
    const auto batch = jobs.dispatch_batch({[&] {
        Luminumbra::RunWorkerBoundary(&jobs, "cpu-inline-with-io-stopped", [&] { ran = true; });
    }});
    jobs.wait(batch);
    EXPECT_TRUE(ran);
    jobs.shutdown();
}

TEST(StreamingHardening, WorkerBoundaryRunsInlineInsideSingleWorkerBatch) {
    Luminumbra::JobSystem jobs;
    Luminumbra::JobSystem other;
    Luminumbra::JobSystem stopped;
    jobs.startup(1);
    other.startup(1);
    EXPECT_FALSE(jobs.is_current_worker());
    std::packaged_task<std::thread::id()> task([&] {
        const auto worker = std::this_thread::get_id();
        EXPECT_TRUE(jobs.is_current_worker());
        EXPECT_FALSE(other.is_current_worker());
        std::thread::id nested;
        Luminumbra::RunWorkerBoundary(&jobs, "test-persistence", [&] {
            EXPECT_EQ(std::this_thread::get_id(), worker);
            Luminumbra::RunWorkerBoundary(
                &jobs, "test-persistence", [&] { nested = std::this_thread::get_id(); });
        });
        EXPECT_EQ(nested, worker);
        EXPECT_THROW(Luminumbra::RunWorkerBoundary(
                         &jobs, "test-persistence", [] { throw std::runtime_error("read"); }),
                     std::runtime_error);
        Luminumbra::RunWorkerBoundary(&other, "test-persistence", [&] {
            EXPECT_TRUE(other.io_executor().is_current_worker());
            EXPECT_FALSE(other.is_current_worker());
            EXPECT_FALSE(jobs.is_current_worker());
            EXPECT_NE(std::this_thread::get_id(), worker);
        });
        bool ran = false;
        EXPECT_THROW(
            Luminumbra::RunWorkerBoundary(&stopped, "test-persistence", [&] { ran = true; }),
            Luminumbra::WorkerBoundaryUnavailable);
        EXPECT_FALSE(ran);
        return worker;
    });
    auto completed = task.get_future();
    const auto batch = jobs.dispatch_batch({[&] {
        task();
    }});
    jobs.wait(batch);
    EXPECT_NE(completed.get(), std::this_thread::get_id());
    jobs.shutdown();
    EXPECT_FALSE(jobs.is_current_worker());
}

TEST(StreamingHardening, WorkerBoundaryPreservesCompletionExceptionsAndStandaloneExecution) {
    const auto owner = std::this_thread::get_id();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    std::thread::id completed;
    Luminumbra::RunWorkerBoundary(
        &jobs, "test-persistence", [&] { completed = std::this_thread::get_id(); });
    EXPECT_NE(completed, owner);
    EXPECT_THROW(Luminumbra::RunWorkerBoundary(
                     &jobs, "test-persistence", [] { throw std::runtime_error("read"); }),
                 std::runtime_error);
    Luminumbra::RunWorkerBoundary(
        nullptr, "test-persistence", [&] { completed = std::this_thread::get_id(); });
    EXPECT_EQ(completed, owner);
    jobs.shutdown();
    completed = {};
    EXPECT_THROW(
        Luminumbra::RunWorkerBoundary(&jobs, "test-persistence", [&] { completed = owner; }),
        std::runtime_error);
    EXPECT_EQ(completed, std::thread::id{});
}

TEST(StreamingHardening, ExplicitMaintenanceTransactionsRetainTheirWorkerBoundaryOwnership) {
    const TempSaveDir storage("transaction_owner");
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const auto owner = std::this_thread::get_id();
    std::thread::id completed;
    {
        Persistence::SaveTransaction transaction(
            storage.path, 0, {}, &Persistence::WorldSaveService::member_digest);
        std::vector<std::string> errors;
        ASSERT_TRUE(transaction.begin(&errors));
        EXPECT_EQ(Persistence::SaveTransaction::active_for(storage.path / "other"), nullptr);
        Luminumbra::RunWorkerBoundary(&jobs, "test-persistence", [&] {
            completed = std::this_thread::get_id();
            EXPECT_EQ(Persistence::SaveTransaction::active_for(storage.path), &transaction);
        });
        EXPECT_EQ(completed, owner);
        jobs.shutdown();
        EXPECT_THROW(Luminumbra::RunWorkerBoundary(
                         &jobs, "test-persistence", [] { throw std::runtime_error("read"); }),
                     std::runtime_error);
        transaction.abort(&errors);
        EXPECT_TRUE(errors.empty());
    }
    completed = {};
    EXPECT_THROW(
        Luminumbra::RunWorkerBoundary(&jobs, "test-persistence", [&] { completed = owner; }),
        Luminumbra::WorkerBoundaryUnavailable);
    EXPECT_EQ(completed, std::thread::id{});
}

TEST(StreamingHardening, SessionSaveDigestFreezeAndFarCaptureNeverOpenFilesOnOwner) {
    const TempSaveDir storage("owner_reads");
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(std::string(LUMINUMBRA_SOURCE_ROOT) +
                        static_cast<char>(fs::path::preferred_separator));
    session.SetSaveRootPath(storage.path);
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    session.SetAetherStateEnabled(false);
    session.SetRegionSchedulerConfig({1, 1, 1});
    ASSERT_TRUE(session.CreateWorld("Owner reads", "1337", "default"));
    const OwnerReadProbe probe;
    ASSERT_TRUE(session.SaveWorldState());
    EXPECT_GT(probe.reads(), 0);
    EXPECT_EQ(probe.owner_reads(), 0);

    probe.reset();
    EXPECT_FALSE(session.ComputeChunkStateHash().empty());
    EXPECT_GT(probe.reads(), 0);
    EXPECT_EQ(probe.owner_reads(), 0);

    // Source capture requires caller-owned storage and an explicit clock in
    // addition to frame/read bounds. A fixed clock isolates the frame deadline.
    World::FarWorldAuthorityConfig config{
        {512, 1048576, 64, std::make_shared<World::FarVolumeMemoryPool>(64u * 1024u * 1024u)},
        {{64, 128, 256, 256, 4194304, 16777216, 4194304, 16777216, 131072},
         4,
         {[](const void*) noexcept -> std::uint64_t { return 0; }, nullptr, 1}}};
    std::string error;
    probe.reset();
    ASSERT_TRUE(session.EnableFarWorldAuthorityProducer(config, error)) << error;
    EXPECT_GT(probe.reads(), 0);
    EXPECT_EQ(probe.owner_reads(), 0);
    auto* producer = session.GetFarWorldAuthorityProducer();
    ASSERT_NE(producer, nullptr);
    const std::array<Persistence::WorldSaveService::AuthorityWindow, 1> windows{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer->request_capture(windows));
    session.PumpFarWorldAuthorityCapture();
    ASSERT_TRUE(producer->capture_status().active);
    probe.reset();
    session.PumpFarWorldAuthorityCapture();
    EXPECT_TRUE(producer->capture_status().latest_ready);
    EXPECT_GT(probe.reads(), 0);
    EXPECT_EQ(probe.owner_reads(), 0);

    ASSERT_TRUE(session.SaveWorldState());
    probe.reset();
    session.PumpFarWorldAuthorityCapture();
    EXPECT_GT(probe.reads(), 0);
    EXPECT_EQ(probe.owner_reads(), 0);

    const Luminumbra::world::RegionKey far{40, -40};
    session.PinActiveRegion(far, true);
    probe.reset();
    for (int tick = 0; tick < 3; ++tick) {
        session.RecordActiveRegionWork({far, 5, 0, 0, 0});
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    }
    ASSERT_FALSE(session.GetRegionSchedulerFault());
    EXPECT_EQ(session.GetActiveRegionLedger().records().at(far).state,
              Luminumbra::world::RegionState::Frozen);
    EXPECT_GT(probe.reads(), 0);
    EXPECT_EQ(probe.owner_reads(), 0);

    // Closed-pool refusals do not perform I/O inline, replace a capture, or
    // hang a one-worker host. Restarting the same pool permits a retry.
    ASSERT_TRUE(producer->capture_status().active);
    jobs.shutdown();
    probe.reset();
    EXPECT_NO_THROW(session.PumpFarWorldAuthorityCapture());
    EXPECT_TRUE(producer->capture_status().active);
    for (int frame = 0; frame < 3; ++frame) {
        EXPECT_NO_THROW(session.PumpFarWorldAuthorityCapture());
    }
    EXPECT_FALSE(producer->capture_status().active);
    EXPECT_EQ(producer->capture_status().error,
              World::FarWorldAuthorityProducer::Error::DeadlineExceeded);
    EXPECT_FALSE(producer->capture_status().paused);
    EXPECT_FALSE(session.EnableFarWorldAuthorityProducer(config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(session.GetFarWorldAuthorityProducer(), producer);
    EXPECT_FALSE(session.SaveWorldState());
    EXPECT_EQ(probe.reads(), 0);
    jobs.startup(1);
    ASSERT_TRUE(session.SaveWorldState());
    jobs.shutdown();
    probe.reset();
    EXPECT_NO_THROW(session.PumpFarWorldAuthorityCapture());
    EXPECT_FALSE(producer->capture_status().latest_ready);
    EXPECT_EQ(probe.reads(), 0);

    jobs.startup(1);
    ASSERT_TRUE(Persistence::WorldSaveService::write_file_durably(
        session.GetWorldSaveDir() / "world_info.json", "{"));
    probe.reset();
    (void)session.ComputeChunkStateHash();
    EXPECT_TRUE(session.GetRegionSchedulerFault());
    EXPECT_GT(probe.reads(), 0);
    EXPECT_EQ(probe.owner_reads(), 0);
}

TEST(StreamingHardening, ChunkSdfProvenanceRevisionLifecycleIsSticky) {
    Chunk chunk(IVec3(0, 0, 0));
    EXPECT_EQ(chunk.sdf_provenance(), ChunkSdfProvenance::GeneratedCurrentParams);
    EXPECT_EQ(chunk.voxel_revision(), 0u);
    EXPECT_FALSE(chunk.is_voxel_data_dirty());

    chunk.mark_voxel_data_dirty();
    EXPECT_EQ(chunk.sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
    EXPECT_EQ(chunk.voxel_revision(), 1u);
    EXPECT_TRUE(chunk.is_voxel_data_dirty());
    chunk.clear_voxel_data_dirty();
    EXPECT_EQ(chunk.sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
    EXPECT_EQ(chunk.voxel_revision(), 1u);
    EXPECT_FALSE(chunk.is_voxel_data_dirty());
    chunk.mark_voxel_data_dirty();
    EXPECT_EQ(chunk.voxel_revision(), 2u);

    chunk.mark_sdf_generated_current_params();
    EXPECT_EQ(chunk.sdf_provenance(), ChunkSdfProvenance::GeneratedCurrentParams);
    EXPECT_EQ(chunk.voxel_revision(), 0u);
    EXPECT_FALSE(chunk.is_voxel_data_dirty());
    chunk.mark_sdf_loaded_or_edited();
    EXPECT_EQ(chunk.sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
    EXPECT_EQ(chunk.voxel_revision(), 1u);
    EXPECT_FALSE(chunk.is_voxel_data_dirty());
}

TEST(StreamingHardening, PendingLodPreventsStreamingQuiescence) {
    SHIELD_WorldSystem world(nullptr, nullptr, FixtureParams(), 42);
    entt::registry registry;
    const auto chunk = std::make_shared<Chunk>(IVec3(0));
    chunk->set_state(ChunkState::Ready);
    // Published terrain can remain Ready while its replacement mesh is in flight.
    chunk->current_lod.store(1, std::memory_order_release);
    chunk->pending_lod.store(0, std::memory_order_release);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    world.update(registry, std::vector<Vec3>{}, nullptr);
    const auto& stats = world.get_streaming_telemetry_stats();
    EXPECT_EQ(stats.last_queue_depth, 0u);
    EXPECT_EQ(stats.pending_lod_chunks, 1u);
    EXPECT_FALSE(stats.quiescent());
}

TEST(StreamingHardening, RestoredPendingJobsResetOnlyBeforeExplicitAdoption) {
    WorldStreamingState saved;
    const auto original = std::make_shared<Chunk>(IVec3(0));
    StampChunk(*original, 2u);
    original->pending_promotion_ready.store(true);
    original->pending_promotion_failed.store(true);
    original->pending_generation_ready.store(true);
    original->pending_sdf_data = {1.0f};
    original->pending_heightmap_data = {2.0f};
    original->pending_material_data = {3u};
    ASSERT_TRUE(saved.insert_chunk(original));
    WorldStreamingState restored;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(
        Persistence::SerializeWorldStreamingStateSnapshotJson(saved, true), restored, errors));
    const auto loaded = restored.find_chunk(original->get_id());
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->pending_lod.load(), 0);
    EXPECT_TRUE(loaded->pending_mesh_ready.load());
    // This newly decoded owner has no workers. Only the adoption boundary may
    // retire serialized reservations; ordinary live adoption preserves them.
    loaded->pending_water_mesh_generated.store(true);
    const auto stamp = loaded->authority_stamp();
    const auto sdf = loaded->sdf_data;
    const auto terrain_version = loaded->mesh_version.load();
    const auto water_version = loaded->water_mesh_version.load();
    loaded->reset_pending_jobs();
    EXPECT_EQ(loaded->pending_lod.load(), -1);
    EXPECT_FALSE(loaded->pending_mesh_ready.load());
    EXPECT_FALSE(loaded->pending_water_mesh_generated.load());
    EXPECT_FALSE(loaded->pending_mesh_failed.load());
    EXPECT_FALSE(loaded->pending_promotion_ready.load());
    EXPECT_FALSE(loaded->pending_promotion_failed.load());
    EXPECT_FALSE(loaded->pending_generation_ready.load());
    EXPECT_TRUE(loaded->pending_mesh_vertices.empty());
    EXPECT_TRUE(loaded->pending_mesh_indices.empty());
    EXPECT_TRUE(loaded->pending_water_mesh_vertices.empty());
    EXPECT_TRUE(loaded->pending_water_mesh_indices.empty());
    EXPECT_TRUE(loaded->pending_sdf_data.empty());
    EXPECT_TRUE(loaded->pending_heightmap_data.empty());
    EXPECT_TRUE(loaded->pending_material_data.empty());
    SHIELD_WorldSystem world(nullptr, nullptr, FixtureParams(), 42);
    ASSERT_TRUE(world.adopt_streamed_chunk(loaded));
    EXPECT_EQ(loaded->authority_stamp(), stamp);
    EXPECT_EQ(loaded->sdf_data, sdf);
    EXPECT_EQ(loaded->mesh_version.load(), terrain_version);
    EXPECT_EQ(loaded->water_mesh_version.load(), water_version);
    loaded->pending_water_mesh_generated.store(true);
    loaded->normalize_for_park();
    EXPECT_FALSE(loaded->pending_water_mesh_generated.load());
    EXPECT_EQ(loaded->authority_stamp(), stamp);
    EXPECT_EQ(loaded->sdf_data, sdf);
    EXPECT_EQ(original->pending_lod.load(), 0);
    EXPECT_TRUE(original->pending_mesh_ready.load());
}

TEST(StreamingHardening, UnpublishedBatchesPreventStreamingQuiescence) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto params = FixtureParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 8.0f;
    SHIELD_WorldSystem world(&jobs, nullptr, params, 42);
    entt::registry registry;
    const Vec3 anchor(8.0f);
    ASSERT_TRUE(world.PrepareTerrainVoxelEdit(anchor, 1.0f));
    // Tick-keyed publication keeps the real mesh batch outstanding regardless
    // of worker timing. The streaming activation pass runs on every fourth
    // anchored update, so no additional chunks activate during the first three.
    world.begin_tick(0);
    world.update(registry, anchor, nullptr);
    world.quiesce_streaming_jobs_for_save();
    world.update(registry, anchor, nullptr);
    // Contract: save quiescence only finishes workers. It never publishes, so
    // the completed batch stays in the telemetry queue depth (the depth counts
    // unpublished mesh work) until its due tick. Pending work is reported, not
    // hidden, and the stats are not quiescent.
    const auto pending = world.get_streaming_telemetry_stats();
    EXPECT_EQ(pending.last_queue_depth, 1u);
    EXPECT_EQ(pending.generation_batches, 0u);
    EXPECT_FALSE(pending.promotion_pending);
    EXPECT_EQ(pending.meshing_batches, 1u);
    EXPECT_EQ(pending.pending_lod_chunks, 1u);
    EXPECT_FALSE(pending.quiescent());
    const auto chunk = world.find_streamed_chunk(IVec3(0));
    ASSERT_NE(chunk, nullptr);
    const auto published_mesh_version = chunk->mesh_version.load();
    const auto published_lod = chunk->current_lod.load();
    EXPECT_EQ(chunk->pending_lod.load(), 0);

    // The fixed activation latency is eight ticks: one tick before the due tick
    // the batch is still unpublished and every pending figure is unchanged. This
    // step deliberately skips world.update(): the fourth anchored update runs the
    // streaming activation pass, which requests the surrounding chunks and would
    // add unrelated generation work before the due tick.
    world.begin_tick(7);
    world.activate_due(7);
    const auto before_due = world.get_streaming_telemetry_stats();
    EXPECT_EQ(before_due.last_queue_depth, pending.last_queue_depth);
    EXPECT_EQ(before_due.generation_batches, pending.generation_batches);
    EXPECT_EQ(before_due.promotion_pending, pending.promotion_pending);
    EXPECT_EQ(before_due.meshing_batches, pending.meshing_batches);
    EXPECT_EQ(before_due.pending_lod_chunks, pending.pending_lod_chunks);
    EXPECT_FALSE(before_due.quiescent());
    EXPECT_EQ(chunk->pending_lod.load(), 0);
    EXPECT_EQ(chunk->mesh_version.load(), published_mesh_version);
    EXPECT_EQ(chunk->current_lod.load(), published_lod);

    // Publishing the batch, rather than merely finishing its workers, releases
    // the reload completion guard and drops the queue depth to zero. This is the
    // third anchored update, so no activation pass runs and no new chunks load.
    world.begin_tick(8);
    world.activate_due(8);
    world.update(registry, anchor, nullptr);
    const auto complete = world.get_streaming_telemetry_stats();
    EXPECT_EQ(complete.last_queue_depth, 0u);
    EXPECT_EQ(complete.generation_batches, 0u);
    EXPECT_FALSE(complete.promotion_pending);
    EXPECT_EQ(complete.meshing_batches, 0u);
    EXPECT_EQ(complete.pending_lod_chunks, 0u);
    EXPECT_TRUE(complete.quiescent());
    EXPECT_EQ(chunk->pending_lod.load(), -1);
    EXPECT_GT(chunk->mesh_version.load(), published_mesh_version);
}

TEST(StreamingHardening, ScriptedDigPreparesFullLatticesBelowSurfaceBand) {
    auto params = FixtureParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 64.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 42);
    // Eight chunks meet here, far below the surface band at y=64.
    const Vec3 center(16.0f, -64.0f, 16.0f);
    ASSERT_FALSE(world.find_streamed_chunk(IVec3(1, -4, 1)));
    ASSERT_TRUE(world.PrepareTerrainVoxelEdit(center, 3.0f));
    for (int z = 0; z <= 1; ++z)
        for (int y = -5; y <= -4; ++y)
            for (int x = 0; x <= 1; ++x) {
                const auto chunk = world.find_streamed_chunk(IVec3(x, y, z));
                ASSERT_TRUE(chunk);
                ASSERT_EQ(chunk->sdf_data.size(), 17u * 17u * 17u);
            }
    ASSERT_EQ(world.EditTerrainVoxel(center, 3.0f, false, nullptr), 8);
    const auto chunk = world.find_streamed_chunk(IVec3(1, -4, 1));
    ASSERT_TRUE(chunk);
    EXPECT_EQ(chunk->sdf_data.front(), 3.0f);
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
    const auto carved = chunk->sdf_data;
    ASSERT_TRUE(world.PrepareTerrainVoxelEdit(center, 3.0f));
    EXPECT_EQ(chunk->sdf_data, carved); // Preparation preserves earlier edits.
    EXPECT_EQ(world.EditTerrainVoxel(center, 3.0f, false, nullptr), 0); // Already air.
    EXPECT_EQ(chunk->sdf_data, carved);
}

TEST(StreamingHardening, ScriptedDigPromotesCoarseTerrainBeforeEditing) {
    auto params = FixtureParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 64.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 42);
    const Vec3 center(8.0f, -56.0f, 8.0f);
    const auto coarse = std::make_shared<Chunk>(IVec3(0, -4, 0));
    world.GenerateChunkData(*coarse, 4);
    ASSERT_TRUE(coarse->sdf_data.empty());
    ASSERT_FALSE(coarse->heightmap_data.empty());
    ASSERT_TRUE(world.adopt_streamed_chunk(coarse));
    ASSERT_TRUE(world.PrepareTerrainVoxelEdit(center, 3.0f));
    ASSERT_EQ(coarse->sdf_data.size(), 17u * 17u * 17u);
    ASSERT_EQ(world.EditTerrainVoxel(center, 3.0f, false, nullptr), 1);
    EXPECT_EQ(coarse->sdf_data[8u + 8u * 17u + 8u * 17u * 17u], 3.0f);
}

TEST(StreamingHardening, ScriptedDigRefusesMalformedTerrainAndUnboundedRequests) {
    SHIELD_WorldSystem world(nullptr, nullptr, FixtureParams(), 42);
    const Vec3 center(8.0f, -56.0f, 8.0f);
    const auto malformed = std::make_shared<Chunk>(IVec3(0, -4, 0));
    malformed->sdf_data = {-1.0f};
    ASSERT_TRUE(world.adopt_streamed_chunk(malformed));
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(center, 3.0f));
    EXPECT_EQ(malformed->sdf_data, std::vector<float>{-1.0f});
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(center, 0.0f));
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(center, 17.0f));
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(Vec3(32001.0f, 0.0f, 0.0f), 1.0f));
}

TEST(StreamingHardening, ChunkRecordEditedFlagRestoresOnlyDurableAuthority) {
    Persistence::WorldSaveService service;
    std::vector<std::string> errors;

    TempSaveDir pristine_dir("pristine_provenance");
    WorldStreamingState pristine;
    auto pristine_chunk = pristine.get_or_create_chunk(IVec3(0, 0, 0));
    pristine_chunk->sdf_data = {-1.0f, 1.0f};
    pristine_chunk->mark_sdf_generated_current_params();
    ASSERT_TRUE(service.save_world(pristine, pristine_dir.path, &errors));
    WorldStreamingState pristine_loaded;
    ASSERT_TRUE(service.load_world(pristine_loaded, pristine_dir.path, errors));
    ASSERT_EQ(pristine_loaded.size(), 1u);
    EXPECT_EQ(pristine_loaded.snapshot_chunks().front()->sdf_provenance(),
              ChunkSdfProvenance::GeneratedCurrentParams);
    EXPECT_EQ(pristine_loaded.snapshot_chunks().front()->voxel_revision(), 0u);

    TempSaveDir edited_dir("edited_provenance");
    WorldStreamingState edited;
    auto edited_chunk = edited.get_or_create_chunk(IVec3(0, 0, 0));
    edited_chunk->sdf_data = {-2.0f, 2.0f};
    edited_chunk->mark_voxel_data_dirty();
    errors.clear();
    ASSERT_TRUE(service.save_world(edited, edited_dir.path, &errors));
    edited_chunk->clear_voxel_data_dirty();
    EXPECT_EQ(edited_chunk->sdf_provenance(), ChunkSdfProvenance::LoadedOrEdited);
    WorldStreamingState edited_loaded;
    ASSERT_TRUE(service.load_world(edited_loaded, edited_dir.path, errors));
    ASSERT_EQ(edited_loaded.size(), 1u);
    EXPECT_EQ(edited_loaded.snapshot_chunks().front()->sdf_provenance(),
              ChunkSdfProvenance::LoadedOrEdited);
    EXPECT_EQ(edited_loaded.snapshot_chunks().front()->voxel_revision(), 1u);
}

TEST(StreamingHardening, FarLodSnapshotFiltersAndOrdersNegativeRegionWithHalo) {
    const TerrainGenParams params = FixtureParams();
    SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    const std::size_t full_lattice = static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_X + 1) *
                                     static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_Y + 1) *
                                     static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_Z + 1);
    const auto adopt =
        [&](const IVec3& coords, bool material, bool malformed_sdf, bool malformed_material) {
            auto chunk = std::make_shared<Chunk>(coords);
            chunk->sdf_data.assign(malformed_sdf ? 3u : full_lattice, static_cast<float>(coords.y));
            if (material) {
                chunk->material_data.assign(malformed_material ? 3u : full_lattice,
                                            static_cast<u8>(coords.y + 8));
            }
            EXPECT_TRUE(world.adopt_streamed_chunk(chunk));
        };
    adopt(IVec3(-33, 2, -33), true, false, false); // negative halo
    adopt(IVec3(-32, 1, -32), false, false, false);
    adopt(IVec3(-32, -1, -32), true, false, false);
    adopt(IVec3(0, 0, 0), true, false, false);    // positive halo
    adopt(IVec3(1, 0, 0), true, false, false);    // outside halo
    adopt(IVec3(-31, 0, -31), true, true, false); // malformed SDF
    adopt(IVec3(-30, 0, -30), true, false, true); // malformed material

    const auto snapshot = world.capture_far_lod_sdf_snapshot(-1, -1);
    ASSERT_TRUE(snapshot);
    ASSERT_EQ(snapshot->entries.size(), 4u);
    EXPECT_EQ(snapshot->entries[0].coords, IVec3(-33, 2, -33));
    EXPECT_EQ(snapshot->entries[1].coords, IVec3(-32, -1, -32));
    EXPECT_EQ(snapshot->entries[2].coords, IVec3(-32, 1, -32));
    EXPECT_EQ(snapshot->entries[3].coords, IVec3(0, 0, 0));
    EXPECT_TRUE(snapshot->entries[2].payload->material_data.empty());
    EXPECT_EQ(snapshot->entries[1].payload->material_data.size(), full_lattice);
}

// Independent full-map oracle, retaining the old eligibility and z/x/y ordering.
void ExpectFarCaptureMatchesFullScan(SHIELD_WorldSystem& world, int rx, int rz) {
    const auto copies = world.snapshot_copies();
    const auto visits = world.far_lod_capture_input_items();
    const auto captured = world.capture_far_lod_sdf_snapshot(rx, rz);
    ASSERT_TRUE(captured);
    EXPECT_EQ(world.snapshot_copies(), copies);
    constexpr std::size_t samples = 17u * 17u * 17u;
    std::vector<std::shared_ptr<Chunk>> expected;
    std::size_t participants = 0;
    for (const auto& chunk : world.snapshot_authoritative_chunks()) {
        const auto coords = chunk->get_coords();
        const bool in_footprint = coords.x >= rx * 32 - 1 && coords.x <= rx * 32 + 32 &&
                                  coords.z >= rz * 32 - 1 && coords.z <= rz * 32 + 32;
        participants += in_footprint ? 1u : 0u;
        if (chunk->get_state() != ChunkState::Loading && chunk->sdf_data.size() == samples &&
            (chunk->material_data.empty() || chunk->material_data.size() == samples) &&
            in_footprint) {
            expected.push_back(chunk);
        }
    }
    EXPECT_EQ(world.far_lod_capture_input_items() - visits, participants);
    std::sort(expected.begin(), expected.end(), [](const auto& lhs, const auto& rhs) {
        const auto a = lhs->get_coords();
        const auto b = rhs->get_coords();
        return std::tuple(a.z, a.x, a.y) < std::tuple(b.z, b.x, b.y);
    });
    ASSERT_EQ(captured->entries.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        const auto& entry = captured->entries[index];
        const auto& chunk = expected[index];
        ASSERT_TRUE(entry.payload);
        EXPECT_EQ(entry.coords, chunk->get_coords());
        EXPECT_EQ(entry.provenance, chunk->sdf_provenance());
        EXPECT_EQ(entry.voxel_revision, chunk->voxel_revision());
        EXPECT_EQ(entry.authority_durable, !chunk->is_voxel_data_dirty());
        EXPECT_EQ(entry.payload->coords, chunk->get_coords());
        EXPECT_EQ(entry.payload->revision, chunk->voxel_revision());
        EXPECT_EQ(entry.payload->source_kind,
                  chunk->has_terrain_authority() ? World::FarLodBrickSourceKind::Authoritative
                                                 : World::FarLodBrickSourceKind::RegenerableCache);
        ASSERT_EQ(entry.payload->sdf_data.size(), chunk->sdf_data.size());
        EXPECT_EQ(std::memcmp(entry.payload->sdf_data.data(),
                              chunk->sdf_data.data(),
                              chunk->sdf_data.size() * sizeof(float)),
                  0);
        EXPECT_EQ(entry.payload->material_data, chunk->material_data);
    }
}

TEST(StreamingHardening, FarAuthorityCaptureMatchesFullScanAcrossSeededResidencyChanges) {
    auto params = FixtureParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 8.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    world.set_durable_residency(true);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    u32 random = 0x610u;
    const auto next = [&random] {
        random = random * 1664525u + 1013904223u;
        return random;
    };
    constexpr std::array coordinates{-33, -32, -1, 0, 1, 31, 32, 33, 64};
    std::vector<std::shared_ptr<Chunk>> roster;
    for (int round = 0; round < 4; ++round) {
        SCOPED_TRACE(round);
        for (int item = 0; item < 12; ++item) {
            const int x = coordinates[next() % coordinates.size()];
            const int z = coordinates[next() % coordinates.size()];
            const int y = round * 12 + item;
            auto chunk = std::make_shared<Chunk>(IVec3(x, y - 24, z));
            chunk->sdf_data.assign(item == 0 ? 3u : 17u * 17u * 17u,
                                   static_cast<float>(item - round));
            chunk->sdf_data[0] = std::bit_cast<float>(0x80000000u); // negative zero
            if (item % 3 == 0) {
                chunk->material_data.assign(item == 3 ? 3u : 17u * 17u * 17u,
                                            static_cast<u8>(item));
            }
            chunk->mark_voxel_data_dirty();
            ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
            if (item == 1) {
                chunk->set_state(ChunkState::Loading);
            }
            roster.push_back(chunk);
        }
        for (int rz = -1; rz <= 1; ++rz) {
            for (int rx = -1; rx <= 1; ++rx) {
                ExpectFarCaptureMatchesFullScan(world, rx, rz);
            }
        }
        for (const auto& chunk : roster) {
            chunk->set_state(ChunkState::Loading);
        }
        // Four updates reach the ordinary eviction cadence, with a minimal wanted disc.
        // Keep synthetic partial lattices out of meshing until eviction runs before dispatch.
        for (int frame = 0; frame < 4; ++frame) {
            if (frame == 3) {
                for (const auto& chunk : roster) {
                    chunk->set_state(ChunkState::Idle);
                }
            }
            world.update(registry, Vec3(32008.0f, 8.0f, 32008.0f), nullptr);
            world.wait_for_streaming_jobs();
        }
        ASSERT_GT(world.parking_status().parked_count, 0u);
        for (int rx = -1; rx <= 1; ++rx) {
            ExpectFarCaptureMatchesFullScan(world, rx, rx);
        }
        const auto parked = world.snapshot_parked_chunks();
        ASSERT_GT(parked.size(), 1u);
        const auto chosen_index = next() % parked.size();
        const auto chosen = parked[chosen_index];
        ASSERT_TRUE(world.unpark_chunk(chosen->get_id()));
        ExpectFarCaptureMatchesFullScan(world, 0, 0);
        // Replace a parked identity through the public adoption path.
        const auto replaced = parked[(chosen_index + 1) % parked.size()];
        ASSERT_FALSE(world.find_streamed_chunk(replaced->get_coords()));
        auto replacement = std::make_shared<Chunk>(replaced->get_coords());
        replacement->sdf_data.assign(17u * 17u * 17u, 9.0f);
        replacement->mark_voxel_data_dirty();
        ASSERT_TRUE(world.adopt_streamed_chunk(replacement));
        world.set_durable_residency(false);
        ExpectFarCaptureMatchesFullScan(world, -1, -1);
        world.set_durable_residency(true);
    }
    world.set_durable_chunk_loader([](const IVec3&) { return std::shared_ptr<Chunk>{}; }, {});
    std::vector<IVec3> durable;
    const auto parked = world.snapshot_parked_chunks();
    ASSERT_GT(parked.size(), 1u);
    for (std::size_t index = 0; index < parked.size(); ++index) {
        const auto& chunk = parked[index];
        // Retain one dirty parked chunk to exercise clear with both indexes populated.
        if (index != 0) {
            chunk->clear_voxel_data_dirty();
            chunk->clear_water_state_dirty();
        }
        durable.push_back(chunk->get_coords());
    }
    world.remember_durable_chunks(durable);
    world.release_clean_parked_chunks();
    EXPECT_EQ(world.parking_status().parked_count, 1u);
    for (int rz = -1; rz <= 1; ++rz) {
        for (int rx = -1; rx <= 1; ++rx) {
            ExpectFarCaptureMatchesFullScan(world, rx, rz);
        }
    }
    world.clear_world(nullptr);
    for (int rz = -1; rz <= 1; ++rz) {
        for (int rx = -1; rx <= 1; ++rx) {
            ExpectFarCaptureMatchesFullScan(world, rx, rz);
        }
    }
}

TEST(StreamingHardening, FarAuthorityCaptureTickVisitsOnlyFootprintParticipants) {
    SHIELD_WorldSystem world(nullptr, nullptr, FixtureParams(), kSeed);
    // A 5,614-resident world: unrelated and malformed chunks must not be staged.
    for (int item = 0; item < 5611; ++item) {
        ASSERT_TRUE(world.adopt_streamed_chunk(std::make_shared<Chunk>(IVec3(1000 + item, 0, 0))));
    }
    constexpr std::array levels{Chunk::kPackedMinY, Chunk::kPackedMaxY, 0};
    for (std::size_t item = 0; item < levels.size(); ++item) {
        auto chunk = std::make_shared<Chunk>(IVec3(0, levels[item], 0));
        if (item != 2) {
            chunk->sdf_data.assign(17u * 17u * 17u, -1.0f);
        }
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    }
    for (int tick = 0; tick < 3; ++tick) {
        world.begin_tick(tick);
        const auto visits = world.far_lod_capture_input_items();
        const auto copies = world.snapshot_copies();
        for (int preparation = 0; preparation < 3; ++preparation) {
            const auto capture = world.capture_far_lod_sdf_snapshot(0, 0);
            ASSERT_TRUE(capture);
            EXPECT_EQ(capture->entries.size(), 2u);
        }
        EXPECT_EQ(world.far_lod_capture_input_items() - visits, 9u);
        EXPECT_EQ(world.snapshot_copies(), copies);
    }
    const auto visits = world.far_lod_capture_input_items();
    EXPECT_FALSE(world.capture_far_lod_sdf_snapshot(std::numeric_limits<int>::max(), 0));
    EXPECT_FALSE(world.capture_far_lod_sdf_snapshot(0, std::numeric_limits<int>::min()));
    EXPECT_EQ(world.far_lod_capture_input_items(), visits);
}

TEST(StreamingHardening, PristineTileBuildIsDeterministic) {
    const TerrainGenParams params = FixtureParams();
    const SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    const u64 ph = World::ComputeTerrainParamsHash(params, kSeed);

    const World::FarLodTile a =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, 0, 0, ph);
    const World::FarLodTile b =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, 0, 0, ph);
    EXPECT_FALSE(a.edited);
    EXPECT_EQ(World::ComputeFarLodTileHash(a), World::ComputeFarLodTileHash(b));
    // Different region / tier must hash differently.
    const World::FarLodTile other =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, 1, 0, ph);
    EXPECT_NE(World::ComputeFarLodTileHash(a), World::ComputeFarLodTileHash(other));
    const World::FarLodTile f2 =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F2, 0, 0, ph);
    EXPECT_NE(World::ComputeFarLodTileHash(a), World::ComputeFarLodTileHash(f2));
}

// The store record id distinguishes adjacent regions and the two tiers but is a
// pure function of (tier, rx, rz) — re-deriving it is byte-exact. Within the
// documented packing range it never collides for distinct in-range keys.
TEST(StreamingHardening, TileRecordIdIsDeterministicAndDistinct) {
    using World::FarLodStore;
    using World::FarLodTier;
    EXPECT_EQ(FarLodStore::tile_record_id(FarLodTier::F1, 3, -5),
              FarLodStore::tile_record_id(FarLodTier::F1, 3, -5));
    EXPECT_NE(FarLodStore::tile_record_id(FarLodTier::F1, 3, -5),
              FarLodStore::tile_record_id(FarLodTier::F1, 4, -5));
    EXPECT_NE(FarLodStore::tile_record_id(FarLodTier::F1, 3, -5),
              FarLodStore::tile_record_id(FarLodTier::F1, 3, -4));
    EXPECT_NE(FarLodStore::tile_record_id(FarLodTier::F1, 3, -5),
              FarLodStore::tile_record_id(FarLodTier::F2, 3, -5));
}

// SEAM CONTRACT: the max-X column of region (rx,rz) is byte-equal to the min-X
// column of region (rx+1,rz). A region exactly on the seam must stitch.
TEST(StreamingHardening, AdjacentRegionsShareBorderColumnExactly) {
    const TerrainGenParams params = FixtureParams();
    const SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    const u64 ph = World::ComputeTerrainParamsHash(params, kSeed);

    const World::FarLodTile left =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, 0, 0, ph);
    const World::FarLodTile right =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, 1, 0, ph);
    const u32 n = left.samples_per_side;
    ASSERT_EQ(right.samples_per_side, n);
    for (u32 z = 0; z < n; ++z) {
        const std::size_t li = static_cast<std::size_t>(z) * n + (n - 1u);
        const std::size_t ri = static_cast<std::size_t>(z) * n;
        EXPECT_EQ(left.height_q[li], right.height_q[ri]) << "row " << z << " height";
        EXPECT_EQ(left.material[li], right.material[ri]) << "row " << z << " material";
        EXPECT_EQ(left.flags[li], right.flags[ri]) << "row " << z << " flags";
    }
    // ... and across the Z seam too.
    const World::FarLodTile up =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, 0, 1, ph);
    for (u32 x = 0; x < n; ++x) {
        const std::size_t bi = static_cast<std::size_t>(n - 1u) * n + x; // max-Z row of (0,0)
        const std::size_t ti = static_cast<std::size_t>(0) * n + x;      // min-Z row of (0,1)
        EXPECT_EQ(left.height_q[bi], up.height_q[ti]) << "col " << x << " z-seam height";
    }
}

TEST(StreamingHardening, TilePersistenceRoundTripsExactly) {
    const TerrainGenParams params = FixtureParams();
    const SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    const u64 ph = World::ComputeTerrainParamsHash(params, kSeed);

    TempSaveDir dir("tile");
    const World::FarLodStore store(dir.path);

    const World::FarLodTile tile =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, -1, 2, ph);
    std::vector<std::string> errors;
    ASSERT_TRUE(store.save_tile(tile, &errors)) << (errors.empty() ? "" : errors.front());

    World::FarLodTile loaded;
    ASSERT_TRUE(store.load_tile(World::FarLodTier::F1, -1, 2, ph, loaded, &errors));
    EXPECT_EQ(loaded.samples_per_side, tile.samples_per_side);
    EXPECT_EQ(loaded.params_hash, tile.params_hash);
    EXPECT_EQ(loaded.edited, tile.edited);
    // Every sample array byte-identical.
    ASSERT_EQ(loaded.height_q.size(), tile.height_q.size());
    EXPECT_EQ(loaded.height_q, tile.height_q);
    EXPECT_EQ(loaded.material, tile.material);
    EXPECT_EQ(loaded.flags, tile.flags);
    EXPECT_EQ(World::ComputeFarLodTileHash(loaded), World::ComputeFarLodTileHash(tile));
}

TEST(StreamingHardening, PristineCacheMissesOnParamsMismatch) {
    const TerrainGenParams params = FixtureParams();
    const SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    const u64 ph = World::ComputeTerrainParamsHash(params, kSeed);
    const u64 other = World::ComputeTerrainParamsHash(params, kSeed + 1);
    ASSERT_NE(ph, other);

    TempSaveDir dir("cache");
    const World::FarLodStore store(dir.path);
    std::vector<std::string> errors;

    const World::FarLodTile pristine =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F2, 0, 0, ph);
    ASSERT_TRUE(store.save_tile(pristine, &errors));
    World::FarLodTile loaded;
    EXPECT_FALSE(store.load_tile(World::FarLodTier::F2, 0, 0, other, loaded, &errors))
        << "a params-hash mismatch on a PRISTINE (regenerable) tile must be a clean miss";
    EXPECT_TRUE(errors.empty());
}

// Saving the same tile twice (overwrite) and reloading must yield the identical
// tile — the store is idempotent for a repeated write.
TEST(StreamingHardening, TileSaveIsIdempotent) {
    const TerrainGenParams params = FixtureParams();
    const SHIELD_WorldSystem world(nullptr, nullptr, params, kSeed);
    const u64 ph = World::ComputeTerrainParamsHash(params, kSeed);

    TempSaveDir dir("idem");
    const World::FarLodStore store(dir.path);
    const World::FarLodTile tile =
        World::BuildPristineFarLodTile(world, World::FarLodTier::F1, 2, -3, ph);

    std::vector<std::string> errors;
    ASSERT_TRUE(store.save_tile(tile, &errors));
    ASSERT_TRUE(store.save_tile(tile, &errors)); // overwrite with identical content

    World::FarLodTile loaded;
    ASSERT_TRUE(store.load_tile(World::FarLodTier::F1, 2, -3, ph, loaded, &errors));
    EXPECT_EQ(World::ComputeFarLodTileHash(loaded), World::ComputeFarLodTileHash(tile));
    EXPECT_EQ(loaded.height_q, tile.height_q);
}

// A missing (tier,region) record is a clean miss, not an error — the loader must
// distinguish "not present" from "corrupt".
TEST(StreamingHardening, MissingTileIsCleanMiss) {
    TempSaveDir dir("miss");
    const World::FarLodStore store(dir.path);
    World::FarLodTile loaded;
    std::vector<std::string> errors;
    EXPECT_FALSE(store.load_tile(World::FarLodTier::F1, 99, 99, 0u, loaded, &errors));
    EXPECT_TRUE(errors.empty());
}

// ===========================================================================
// 6. RUN == REPLAY (roundtrip-exact end-to-end): a state built, serialized,
//    loaded, and re-serialized reproduces the SAME canonical bytes regardless
//    of the insertion order used on the rebuild path — the streaming-state
//    determinism contract in one assertion.
// ===========================================================================

TEST(StreamingHardening, RunEqualsReplayThroughSerializationAndReorder) {
    // "Run": build forward, serialize.
    WorldStreamingState run;
    BuildState(run, ForwardOrder());
    const std::string run_json = Persistence::SerializeWorldStreamingStateSnapshotJson(run);

    // "Replay": rebuild the SAME resident set in scrambled order, serialize.
    WorldStreamingState replay;
    BuildState(replay, ScrambledOrder());
    const std::string replay_json = Persistence::SerializeWorldStreamingStateSnapshotJson(replay);

    // Run == replay: byte-exact despite the different build order.
    EXPECT_EQ(run_json, replay_json);

    // And a load of the run bytes re-serializes to the same canonical string.
    WorldStreamingState loaded;
    std::vector<std::string> errors;
    ASSERT_TRUE(Persistence::LoadWorldStreamingStateSnapshotJson(run_json, loaded, errors));
    EXPECT_EQ(run_json, Persistence::SerializeWorldStreamingStateSnapshotJson(loaded));
}
