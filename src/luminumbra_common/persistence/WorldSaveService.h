#pragma once
#include "AuthorityContributor.h"
#include "FarOverlaySave.h"
#include "SaveFormatRegistry.h"
#include "SaveWorkCounts.h"

#include "SaveTransaction.h"
#include "WorldPersistenceRoundtrip.h"
#include "fields/FieldPageState.h"
#include "world/ActiveRegionLedger.h"
#include "world/FarVolumeMemory.h"
#include "world/GroundObjectStore.h"
#include "world/WorldClock.h"
#include "world/WorldStreamingState.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace luminumbra::ai {
struct CreatureSnapshot;
}

namespace Luminumbra::Ecs {
struct EntityRegistrySnapshot;
}

namespace Luminumbra::Containers {
struct ContainerSnapshot;
}

namespace Luminumbra::World {
struct FarOverlayTile;
}

namespace Luminumbra::Persistence {
struct SimulationPendingState;

// Container identities share the regional persistent id space with ground objects, persistent
// plants and creatures, so a regional world admits them the way it admits plant and creature
// identities: each id must be below the ledger's next_persistent_id and unused by every other
// shared identity. Returns the "Corrupt container authority:" refusal, or empty when admitted.
std::string ValidateContainerIdentities(const Containers::ContainerSnapshot& containers,
                                        const world::ActiveRegionLedger& ledger,
                                        const world::GroundObjectStore& ground,
                                        const Ecs::EntityRegistrySnapshot& plants,
                                        const luminumbra::ai::CreatureSnapshot& creatures);
// The same check for callers that already hold the other persistent ids of the session.
std::string ValidateContainerIdentities(const Containers::ContainerSnapshot& containers,
                                        const world::ActiveRegionLedger& ledger,
                                        const world::GroundObjectStore& ground,
                                        const Ecs::EntityRegistrySnapshot& plants,
                                        std::set<std::uint64_t> ids);

// Admission shared by legacy migration, regional resolution and terrain-less reads.
// Active grids must be complete; dormant grids may retain bounded integer truth.
bool HasValidWaterColumnState(const Chunk& chunk);

class CreatedWorldArtifacts;
struct BoundPublicationStage;
namespace detail {
struct CheckpointInputs;
struct NamespaceFlushObservation;
struct StableVolumeIdentity;
} // namespace detail

// Counters describing one incremental save pass over the streaming state.
struct WorldSaveDirtyReport {
    std::size_t chunks_total = 0;
    std::size_t chunks_dirty = 0;
    std::size_t regions_written = 0;
    bool saved = false;
};

// Inputs of the region simulation digest. Priority when ids collide: live over
// parked over durable edited records. Parked is the dirty-chunk parking area
// introduced by a later slice; it is empty until then.
struct RegionDigestInputs {
    std::vector<std::shared_ptr<Chunk>> live;
    std::vector<std::shared_ptr<Chunk>> parked;
    std::vector<IVec3> durable;
    // Legacy admitted saves need no index until their first complete indexed save.
    bool require_index = true;
    // Empty when the region holds no ground objects, preserving its existing digest.
    std::string ground_object_bytes{};
    // Empty when the region owns no field state, preserving its existing digest.
    std::string field_page_bytes{};
};

// Prepared on the owner boundary; chunk references stay fenced until hashing finishes.
// Chunks are already filtered and sorted by id, with live over parked over durable precedence.
struct PreparedRegionDigest {
    std::vector<std::shared_ptr<Chunk>> chunks;
    std::string ground_object_bytes;
    std::string field_page_bytes;
};
std::uint64_t HashPreparedRegionDigest(const PreparedRegionDigest& prepared);
// Binary twin of HashPreparedRegionDigest for the multiplayer session check only. It folds
// the same projection (chunks with simulation authority, ground objects, field pages) through
// Core::SessionDigest and never formats text. Values are not comparable with the text digest.
std::uint64_t HashPreparedRegionSessionDigest(const PreparedRegionDigest& prepared,
                                              AuthorityHashWork* work = nullptr);

// Process-local values only: never serialized or used as a cache key.
struct AuthorityRuntimeHashes {
    std::string wind;
    std::string weather;
    std::string aether;
    std::string scent;
    std::string ecology;
    std::string plant;
    std::string aether_state;
    // Canonical container state bytes; empty when the world holds no containers, in which
    // case the composite hash keeps its legacy bytes.
    std::string containers;
    // Canonical simulated trace field bytes; empty when no traces are stamped, keeping
    // legacy composite hashes byte-identical.
    std::string trace_fields;
    std::string destruction{};
    // Additional canonical state. Contributors must outlive the capture. The legacy
    // clock is already represented in ecology and must not be registered here.
    AuthorityContributorRegistry contributors{};
    // Canonical bytes of the required registered components; empty when there are none.
    std::string components{};
};

// Each legacy consumer selects its own quantity from the same immutable observation.
struct AuthorityHashCapture {
    const std::string streamed;
    const std::string chunk;
    const std::string composite;
    const WorldStreamingStateSubHashes sub;
};

enum class AuthorityCaptureStatus {
    Ready,
    MissingCursor,
    IncompleteOwner,
    PreparationRefused
};
// Bridges the legacy void hash callbacks. The checked API itself returns status.
class AuthorityCaptureRefused final : public std::exception {
public:
    explicit AuthorityCaptureRefused(
        AuthorityCaptureStatus capture_status = AuthorityCaptureStatus::PreparationRefused) noexcept
        : m_status(capture_status) {}
    AuthorityCaptureStatus status() const noexcept {
        return m_status;
    }
    const char* what() const noexcept override {
        return "authority capture refused";
    }

private:
    AuthorityCaptureStatus m_status;
};
// Which slots a consumer reads. Skipped slots stay empty; every requested slot is computed
// from the same observation as a full capture. Single-slot consumers avoid re-serializing
// the streamed state for slots they discard.
enum class AuthorityCaptureParts {
    All,                 // streamed, chunk, composite and sub-hashes
    Composite,           // streamed, chunk and composite
    SubHashes,           // sub-hashes only
    Chunk,               // streamed and chunk only
    StreamedAndSubHashes // streamed and sub-hashes; never prepares regional owners
};
struct AuthorityCaptureResult {
    AuthorityCaptureStatus status = AuthorityCaptureStatus::PreparationRefused;
    std::optional<AuthorityHashCapture> capture;
};

// Settled region digests contain no global scheduling state. Only capture encodes
// the cursor, so reusing the same owners cannot reuse a previous window.
struct AuthorityRegionDigest {
    world::RegionKey key;
    std::uint64_t digest;
};
using AuthorityRegionDigests = std::vector<AuthorityRegionDigest>;

// One participating region in the session check. A frozen region contributes its cached
// ledger stamp (the same value the composite reads); the flag is part of the digest, so peers
// whose ledgers disagree about which regions are frozen are reported as different.
struct SessionRegionDigest {
    world::RegionKey key;
    bool frozen;
    std::uint64_t digest;
};
using SessionRegionDigests = std::vector<SessionRegionDigest>;

// Session-check digest over the same authority state as AuthorityCaptureParts::Composite:
// the world projection (regional digests when given, else every streamed chunk), the six
// runtime slots, and every registered contributor. No text is formatted. Throws
// std::invalid_argument on an unordered region list; callers treat that as a refusal.
[[nodiscard]] std::uint64_t ComputeSessionDigest(const WorldStreamingState& state,
                                                 std::uint64_t water_sim_cursor,
                                                 const std::optional<SessionRegionDigests>& regions,
                                                 const AuthorityRuntimeHashes& runtime,
                                                 AuthorityHashWork* work = nullptr);

// Owner-thread, settled inputs only. Refusal never returns a partially filled capture.
// Absent digests select the legacy streamed slot. An empty list is a regional world.
[[nodiscard]] AuthorityCaptureResult
CaptureAuthorityHashes(const WorldStreamingState& state,
                       std::optional<std::uint64_t> water_sim_cursor,
                       const std::optional<AuthorityRegionDigests>& regional_digests = std::nullopt,
                       const std::string& entity_snapshot_json = {},
                       const AuthorityRuntimeHashes& runtime = {},
                       AuthorityCaptureParts parts = AuthorityCaptureParts::All,
                       AuthoritySubHashMask requested = AuthoritySubHashMask::All,
                       AuthorityHashWork* work = nullptr);

// Caller-selected participating regions, in canonical (x,z) order with no duplicates.
// Frozen digests bypass preparation, matching the settled ledger's existing projection.
struct AuthorityRegionInput {
    world::RegionKey key;
    RegionDigestInputs inputs;
    std::optional<std::uint64_t> frozen_digest;
};
struct AuthorityRegionalInputs {
    std::filesystem::path save_dir;
    bool require_index = true;
    std::vector<AuthorityRegionInput> regions;
};

// Reads, hashes and releases one prepared region at a time. No decoded owner collection
// spans the region loop. SubHashes and StreamedAndSubHashes do not inspect regional inputs.
[[nodiscard]] AuthorityCaptureResult
CaptureAuthorityHashes(const WorldStreamingState& state,
                       std::optional<std::uint64_t> water_sim_cursor,
                       const AuthorityRegionalInputs& regional,
                       const std::string& entity_snapshot_json = {},
                       const AuthorityRuntimeHashes& runtime = {},
                       AuthorityCaptureParts parts = AuthorityCaptureParts::All,
                       AuthoritySubHashMask requested = AuthoritySubHashMask::All,
                       AuthorityHashWork* work = nullptr);

// One owner-thread digest operation admits the index once. Durable authority is cached by
// publication revision and native file versions; live and parked inputs are always projected.
class RegionDigestOperation {
public:
    RegionDigestOperation(const std::filesystem::path& save_dir, bool require_index);
    std::uint64_t digest(world::RegionKey key, const RegionDigestInputs& inputs);
    PreparedRegionDigest prepare(world::RegionKey key, const RegionDigestInputs& inputs);
    [[nodiscard]] std::size_t index_reads() const {
        return m_index_reads;
    }
    [[nodiscard]] std::size_t input_items() const {
        return m_input_items;
    }

private:
    PreparedRegionDigest PrepareChunks(world::RegionKey key, const RegionDigestInputs& inputs);
    std::filesystem::path m_save_dir;
    SnapshotIndex m_index;
    std::uint64_t m_publication_revision = 0;
    bool m_require_index = false;
    std::size_t m_index_reads = 0;
    std::size_t m_input_items = 0;
};

// Persists WorldStreamingState snapshots beneath a world save directory.
//
// Current layout: chunks/region/r.<rx>.<rz>.lmr and world-manifest.json.
// LMR1: magic | u16 version=2 | u16 record_count | record headers | LZ4 payloads.
// Record headers: u64 id | u8 lod | u8 flags | u32 raw_size | u32 compressed_size.
// Lod-0 payloads retain canonical in-memory world_state_snapshot.v1 serialization.
// Obsolete disk formats are refused; migration is not supported.
class WorldSaveService {
public:
    // Simulation edits and synchronous writers share this fence. A detached writer
    // has no live inputs and only needs the disk fence, including in nested writers.
    class LiveSaveOwnership {
    public:
        LiveSaveOwnership();

    private:
        std::unique_lock<std::recursive_mutex> m_live;
    };

    class DetachedWriterScope {
    public:
        DetachedWriterScope();
        ~DetachedWriterScope();
        DetachedWriterScope(const DetachedWriterScope&) = delete;
        DetachedWriterScope& operator=(const DetachedWriterScope&) = delete;
    };

    // Compose multiple persistence operations under the same process ownership.
    // Acquire only after quiescing jobs: a job may itself need a persistence writer.
    // Recursive acquisition lets the ordinary writers retain their own guards.
    // Caller-owned session inputs must remain stable until the sequence returns.
    class SaveOwnership {
    public:
        SaveOwnership();

    private:
        std::unique_lock<std::recursive_mutex> m_lock;
        std::optional<LiveSaveOwnership> m_live;
    };

    // LMR payload wire version; metadata envelopes have their own version boundary.
    static constexpr std::uint16_t kContainerVersion = 2;
    static constexpr std::uint16_t kIndexedMetadataVersion = 3;
    // Revision 0 (absent) predates the portable simplex noise arithmetic.
    static constexpr std::uint32_t kTerrainGenerationRevision = 1;
    struct SaveFormat {
        bool indexed = false;
        bool requires_index = false;
    };
    // Present invalid control files refuse; only v2 metadata/v1 manifests permit index absence.
    static bool read_save_format(const std::filesystem::path& save_dir,
                                 SaveFormat& format,
                                 std::vector<std::string>* errors = nullptr,
                                 const std::stop_token& stop = {},
                                 SnapshotIndex* admitted_index = nullptr);
    // Persistence integration calls this after payload writers and before the final index.
    // A deliberately absent metadata member stays absent; the manifest is always published.
    static bool finalize_indexed_envelope(const std::filesystem::path& save_dir,
                                          std::vector<std::string>* errors = nullptr,
                                          CreatedWorldArtifacts* artifacts = nullptr);
    static constexpr const char* kObsoleteWorldMessage =
        FormatGate{}.stable() ? kPreStableSaveMessage : kLegacyObsoleteMessage;

    static constexpr const char* kObsoleteTerrainMessage =
        "This world predates the current terrain generation and cannot be opened. Create a new "
        "world; "
        "migration is not supported.";

    // Location used only to recognize and refuse obsolete snapshots.
    static std::filesystem::path world_state_path(const std::filesystem::path& save_dir);

    // v2 container locations.
    static std::filesystem::path region_directory(const std::filesystem::path& save_dir);
    static std::filesystem::path
    region_file_path(const std::filesystem::path& save_dir, int rx, int rz);
    static std::filesystem::path world_manifest_path(const std::filesystem::path& save_dir);

    // Mandatory indexed v2 member. The retired sidecar path is recognized only
    // for refusal and interrupted-transaction recovery.
    static constexpr const char* kPlantPath = "chunks/region/plant-entities.json";
    static constexpr const char* kRetiredPlantPath = "chunks/region/plant-identities.json";
    static bool validate_plant_commit(const std::filesystem::path& save_dir,
                                      std::uint64_t minimum_id,
                                      std::vector<std::string>* errors);
    static bool read_plant_cursor(const std::filesystem::path& save_dir,
                                  std::uint64_t& next_id,
                                  std::vector<std::string>* errors);
    static std::filesystem::path plant_entities_path(const std::filesystem::path& save_dir);
    static std::filesystem::path plant_identities_path(const std::filesystem::path& save_dir);
    static bool save_plant_entities(const Luminumbra::Ecs::EntityRegistrySnapshot& snapshot,
                                    const std::filesystem::path& save_dir,
                                    std::vector<std::string>* errors = nullptr);
    // Own the admitted encoding so a compound save serializes plants once,
    // before any payload writes. Empty rosters retain the allocator.
    class PreparedPlantWrite {
    public:
        PreparedPlantWrite() = default;
        PreparedPlantWrite(const PreparedPlantWrite&) = delete;
        PreparedPlantWrite& operator=(const PreparedPlantWrite&) = delete;
        bool prepare(const Ecs::EntityRegistrySnapshot& snapshot,
                     std::vector<std::string>* errors = nullptr);
        bool publish(const std::filesystem::path& save_dir,
                     std::vector<std::string>* errors = nullptr) const;

    private:
        // Bounded by SavedInputLimits::kPlantFileBytes during preparation.
        std::string m_bytes;
        bool m_prepared = false;
    };
    // Only a genuinely absent save is a clean miss.
    static bool load_plant_entities(Luminumbra::Ecs::EntityRegistrySnapshot& out,
                                    const std::filesystem::path& save_dir,
                                    std::vector<std::string>* errors = nullptr,
                                    const std::stop_token& stop = {});

    // Ground object store persisted as region/ground-objects.json (SIBLING to the chunk container).
    // Empty objects and delivery state write no file. Absent file clears both outputs.
    static std::filesystem::path ground_objects_path(const std::filesystem::path& save_dir);
    static bool save_ground_objects(const world::GroundObjectStore& store,
                                    const std::filesystem::path& save_dir,
                                    std::vector<std::string>* errors = nullptr,
                                    const world::GroundNotifications& notifications = {});
    static bool load_ground_objects(world::GroundObjectStore& out,
                                    const std::filesystem::path& save_dir,
                                    std::uint64_t next_id,
                                    std::vector<std::string>* errors = nullptr,
                                    const std::stop_token& stop = {},
                                    world::GroundNotifications* notifications = nullptr);
    // load_world refusal rules for ground objects: every object lies in a region the ledger
    // records and no object was spawned after the metadata clock. Absent file: true.
    static bool validate_ground_objects(const std::filesystem::path& save_dir,
                                        const world::ActiveRegionLedger& ledger,
                                        std::vector<std::string>* errors,
                                        const std::stop_token& stop = {});

    // Nonempty writes require an indexed transaction; empty legacy state is a no-op.
    // Empty state removes field-pages.fpg; verified absence clears the load output.
    static std::filesystem::path field_pages_path(const std::filesystem::path& save_dir);
    static bool save_field_pages(const world::FieldPageState& state,
                                 const std::filesystem::path& save_dir,
                                 std::vector<std::string>* errors = nullptr);
    class PreparedFieldWrite {
    public:
        bool prepare(const world::FieldPageState& state,
                     std::vector<std::string>* errors = nullptr);
        bool publish(const std::filesystem::path& save_dir,
                     std::vector<std::string>* errors = nullptr) const;

    private:
        std::string m_bytes;
        bool m_prepared = false;
    };
    static bool load_field_pages(world::FieldPageState& out,
                                 const std::filesystem::path& save_dir,
                                 std::vector<std::string>* errors = nullptr,
                                 const std::stop_token& stop = {});
    // Every initialized cell and evolution-state owner must have a ledger record.
    static bool validate_field_pages(const std::filesystem::path& save_dir,
                                     const world::ActiveRegionLedger& ledger,
                                     std::vector<std::string>* errors,
                                     const std::stop_token& stop = {});

    static std::filesystem::path active_regions_path(const std::filesystem::path& save_dir);
    static bool save_active_regions(world::ActiveRegionLedger& ledger,
                                    const world::WorldClock& clock,
                                    const std::filesystem::path& save_dir,
                                    std::vector<std::string>* errors = nullptr,
                                    CreatedWorldArtifacts* artifacts = nullptr);
    // Missing file: clear region state at absent_clock and preserve ledger.config().
    // Present file: decode its persisted scheduler settings along with the region state.
    static bool load_active_regions(world::ActiveRegionLedger& ledger,
                                    const std::filesystem::path& save_dir,
                                    std::vector<std::string>* errors = nullptr,
                                    const world::WorldClock& absent_clock =
                                        world::WorldClock{0, world::WorldCalendar::Legacy()},
                                    const std::stop_token& stop = {});
    // Content-only projection region_content_v2: live over parked over durable records flagged
    // edited; pristine chunks excluded. Loading is excluded only for live/parked inputs.
    static std::uint64_t region_simulation_digest(const std::filesystem::path& save_dir,
                                                  world::RegionKey key,
                                                  const RegionDigestInputs& inputs,
                                                  const SnapshotIndex* admitted_index = nullptr);
    // Compatibility call shape: live chunks with no parked inputs, using the same v2 projection.
    static std::uint64_t
    region_simulation_digest(const std::filesystem::path& save_dir,
                             world::RegionKey key,
                             const std::vector<std::shared_ptr<Chunk>>& live_chunks);
    // Preserve braced chunk lists, including {}, without ambiguity with RegionDigestInputs.
    static std::uint64_t
    region_simulation_digest(const std::filesystem::path& save_dir,
                             world::RegionKey key,
                             std::initializer_list<std::shared_ptr<Chunk>> live_chunks);

    // Region addressing: rx = floor(chunk_x / 32), rz = floor(chunk_z / 32).
    static constexpr int kRegionChunkSpan = 32;
    static void region_coords_for_chunk(const IVec3& chunk_coords, int& out_rx, int& out_rz);

    // True only for a valid supported save. Obsolete artifacts are still refused by load_world.
    static bool has_world_save(const std::filesystem::path& save_dir);
    // A ledger or other sibling record alone is not an initial chunk snapshot.
    static bool has_chunk_snapshot(const std::filesystem::path& save_dir);

    // Validates all existing persistence artifacts before a writer may modify them.
    // A missing save is valid. Diagnostics distinguish obsolete, future and corrupt files.
    static bool validate_save(const std::filesystem::path& save_dir,
                              std::vector<std::string>* errors = nullptr,
                              const std::stop_token& stop = {});

    // Read-only catalog inspection. Indexed saves check container structure and all snapshot
    // fingerprints without decoding lod-0 payloads. Unindexed saves use complete validation.
    // This verdict never authorizes loading or writing: those require validate_save/load_world.
    // The optional output stays false on refusal or when indexed payloads were skipped.
    static bool inspect_save(const std::filesystem::path& save_dir,
                             std::vector<std::string>* errors = nullptr,
                             const std::stop_token& stop = {},
                             bool* payloads_verified = nullptr);

    // Uses the same durable temporary-file/atomic replacement path as chunk containers.
    // Refuses an unsupported existing save before touching its metadata.
    static bool save_metadata(const std::string& bytes,
                              const std::filesystem::path& save_dir,
                              std::vector<std::string>* errors = nullptr,
                              CreatedWorldArtifacts* artifacts = nullptr,
                              const std::string& initial_components = {});
    // Prevalidate the incoming pair and keep the installed ledger tick <= clock tick
    // between replacements, including when an explicit snapshot rewinds the clock.
    // Writes are serialized within the process, including nested pair saves and
    // region merges. Callers keep their input objects stable until return.
    static bool save_metadata_and_active_regions(const std::string& bytes,
                                                 world::ActiveRegionLedger& ledger,
                                                 const std::filesystem::path& save_dir,
                                                 std::vector<std::string>* errors = nullptr,
                                                 CreatedWorldArtifacts* artifacts = nullptr);
    // Publish the object store, metadata and ledger at one snapshot commit point.
    static bool
    save_metadata_active_regions_and_ground_objects(const std::string& bytes,
                                                    const world::ActiveRegionLedger& ledger,
                                                    const world::GroundObjectStore& store,
                                                    const world::GroundNotifications& notifications,
                                                    const std::filesystem::path& save_dir,
                                                    std::vector<std::string>* errors = nullptr,
                                                    CreatedWorldArtifacts* artifacts = nullptr,
                                                    const std::string& initial_components = {});

    // Shared read-only clock validation for catalog, explicit snapshots and writers.
    // Missing metadata is a legacy snapshot with a pinned legacy clock and zero water cursor.
    // A present cursor must be an unsigned integer representable by size_t.
    // legacy_ambient_tick receives the optional regions-off ambient tick (0 when absent).
    static bool read_clock_metadata(const std::filesystem::path& save_dir,
                                    world::WorldClock& clock,
                                    bool& requires_active_regions,
                                    std::vector<std::string>* errors = nullptr,
                                    std::optional<Vec3>* ambient_anchor = nullptr,
                                    std::optional<world::WorldCalendar>* render_calendar = nullptr,
                                    std::size_t* water_sim_cursor = nullptr,
                                    const std::stop_token& stop = {},
                                    std::uint64_t* legacy_ambient_tick = nullptr);

    // --- Raw LMR1 record access (far-LOD tiles, ) ---
    // Non-chunk payloads (lod_level 1/2 far tier records) share the chunk
    // region files; these helpers expose the container at record granularity
    // without duplicating the LZ4/layout code. Chunk writes preserve records
    // they do not own and vice versa (merge keyed on (lod_level, id)).
    struct ContainerRecord {
        u64 id = 0;
        u8 lod_level = 0;
        u8 flags = 0;
        std::string payload; // uncompressed payload bytes
    };
    // Reads and decompresses every record of a region file. A missing file is
    // a clean miss: returns true with out_records empty.
    static bool read_container_records(const std::filesystem::path& region_file,
                                       std::vector<ContainerRecord>& out_records,
                                       std::vector<std::string>* errors = nullptr);

    // Decodes the durable lod-0 chunk records from one LMR1 file. A missing
    // file is a clean empty result. Callers such as far-LOD cache recovery use
    // this to overlay simulation truth over older derived records without
    // loading every region in the world.
    static bool read_region_chunks(const std::filesystem::path& region_file,
                                   std::vector<std::shared_ptr<Chunk>>& out_chunks,
                                   std::vector<std::string>* errors = nullptr);

    // Bounded far-cache recovery variant: flagged lod-0 records take the fast path.
    // Unflagged records use cached admission facts to discover persisted water
    // ownership missing its authoritative flag; pristine records stay excluded.
    static bool read_authoritative_region_chunks(const std::filesystem::path& region_file,
                                                 int min_chunk_x,
                                                 int max_chunk_x,
                                                 int min_chunk_z,
                                                 int max_chunk_z,
                                                 std::vector<std::shared_ptr<Chunk>>& out_chunks,
                                                 std::vector<std::string>* errors = nullptr,
                                                 const SnapshotIndex* admitted_index = nullptr);
    // All limits are required and nonzero. Container bytes include controls and derived
    // records. Decoded bytes and headers bound validation of every container
    // record. The records allowance covers edited, water-owned and derived
    // records. Regenerable LOD-0 records only spend parser and byte budgets.
    struct AuthorityReadLimits {
        std::uint64_t members = 0;
        std::uint64_t records = 0;
        std::uint64_t headers = 0;
        std::uint64_t probes = 0;
        std::uint64_t compressed_member_bytes = 0;
        std::uint64_t compressed_total_bytes = 0;
        std::uint64_t decoded_member_bytes = 0;
        std::uint64_t decoded_total_bytes = 0;
        std::uint64_t control_bytes = 0;
    };
    struct AuthorityWindow {
        int min_chunk_x = 0;
        int max_chunk_x = 0;
        int min_chunk_z = 0;
        int max_chunk_z = 0;
    };
    enum class AuthorityMembership {
        ProvenAbsent,
        Present,
        Unavailable
    };
    struct AuthorityMemberEvidence {
        int region_x = 0;
        int region_z = 0;
        std::uint64_t generation = 0;
        AuthorityMembership membership = AuthorityMembership::Unavailable;
    };
    struct AuthorityWindowResult {
        AuthorityWindowResult() = default;
        explicit AuthorityWindowResult(const std::shared_ptr<World::FarVolumeMemoryPool>& memory)
            : members(World::FarVolumePoolAllocator<AuthorityMemberEvidence>(memory))
            , chunks(World::FarVolumePoolAllocator<std::shared_ptr<const Chunk>>(memory)) {}
        // Owns admitted parser/output storage through the last result alias.
        // Declared first so containers are destroyed before their charge.
        std::shared_ptr<const void> storage;
        std::shared_ptr<const std::vector<World::FarOverlayTile>> overlays;
        AuthorityMembership membership = AuthorityMembership::Unavailable;
        std::uint64_t generation = 0;
        std::uint64_t source_identity = 0;
        // Read-local work receipts, including envelope verification and validation
        // outside the window. Process-local only; never serialized.
        std::uint64_t compressed_bytes = 0, decoded_bytes = 0;
        std::vector<AuthorityMemberEvidence, World::FarVolumePoolAllocator<AuthorityMemberEvidence>>
            members;
        std::vector<std::shared_ptr<const Chunk>,
                    World::FarVolumePoolAllocator<std::shared_ptr<const Chunk>>>
            chunks;
        std::string error;
    };
    // Admit once at a committed owner boundary. Failed admission leaves the previous
    // source intact. Quiesce reads before admission. Legacy admission pins generation zero
    // and a process-local identity without creating an index. No handle survives either call.
    // A supplied memory domain admits all owned storage before allocation. Parser
    // scratch uses conservative envelopes; retained capacities follow every output alias.
    class AuthorityWindowReader {
    public:
        enum class AdmissionRefusal {
            None,
            InvalidSource,
            InventoryMismatch
        };
        explicit AuthorityWindowReader(std::shared_ptr<World::FarVolumeMemoryPool> memory = {});
        ~AuthorityWindowReader();
        AuthorityWindowReader(const AuthorityWindowReader&) = delete;
        AuthorityWindowReader& operator=(const AuthorityWindowReader&) = delete;
        bool admit(const std::filesystem::path& save_dir,
                   const AuthorityReadLimits& limits,
                   std::string& error,
                   AdmissionRefusal* refusal = nullptr);
        // Peak scan reservation above the initial path/inventory envelope.
        // Includes retained scan output; zero before admission or without a memory pool.
        [[nodiscard]] std::uint64_t admission_scan_scratch_peak_bytes() const noexcept;
        // Includes a one-chunk XZ halo for shared face/edge/corner contributors,
        // and every Y layer. Outputs are owned and never enter the chunk-reader cache.
        [[nodiscard]] AuthorityWindowResult read(const AuthorityWindow& window,
                                                 const AuthorityReadLimits& limits) const;

    private:
        struct Impl;
        std::shared_ptr<World::FarVolumeMemoryPool> m_memory;
        std::shared_ptr<Impl> m_impl;
    };
    enum class ChunkReadStatus {
        Found,
        Absent,
        Error
    };
    struct ChunkReadResult {
        ChunkReadStatus status = ChunkReadStatus::Absent;
        std::shared_ptr<Chunk> chunk;
        std::string error;
    };
    // Owner-thread state retained by an open world's loader, released with that loader.
    // At most 16 regions / 256 MiB of compressed payload and one admitted envelope.
    class ChunkReader {
    public:
        ChunkReader();
        ~ChunkReader();
        ChunkReader(const ChunkReader&) = delete;
        ChunkReader& operator=(const ChunkReader&) = delete;

    private:
        friend class WorldSaveService;
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
    // Reads the exact lod-0 identity only. Indexed membership is checked before decoding;
    // missing records are distinct from corrupt/unreadable expected authority.
    static ChunkReadResult read_chunk(const std::filesystem::path& save_dir,
                                      const IVec3& coords,
                                      bool require_index = false,
                                      ChunkReader* reader = nullptr);
    // While alive, read_chunk calls on this thread admit each index and verify each region
    // file once, until any publication changes the snapshot. Every use checks fresh bytes.
    // Nested batches share the outer; a supplied ChunkReader persists across batches.
    class ChunkReadBatch {
    public:
        ChunkReadBatch();
        ~ChunkReadBatch();
        ChunkReadBatch(const ChunkReadBatch&) = delete;
        ChunkReadBatch& operator=(const ChunkReadBatch&) = delete;
        ChunkReadBatch(ChunkReadBatch&&) = delete;
        ChunkReadBatch& operator=(ChunkReadBatch&&) = delete;

    private:
        bool m_owner = false;
    };
    // Capture BEFORE serialization; call only after the complete snapshot commits. A changed
    // or saturated revision retains its dirty obligation.
    static std::function<void()>
    chunk_save_acknowledgement(const std::vector<std::shared_ptr<Chunk>>& chunks);
    // Inserts/replaces the given records keyed (lod_level, id), preserving
    // all other records of the file verbatim.
    static bool upsert_container_records(const std::filesystem::path& region_file,
                                         const std::vector<ContainerRecord>& records,
                                         std::vector<std::string>* errors = nullptr);

    // Compose a record update with an authority check under existing ownership.
    // The token must remain on its acquiring thread through publication.
    static bool upsert_container_records(const SaveOwnership& ownership,
                                         const std::filesystem::path& region_file,
                                         const std::vector<ContainerRecord>& records,
                                         std::vector<std::string>* errors = nullptr);

    // Read-only diagnostic of the staging filename base used by region/manifest
    // writers, before the unique temporary suffix. Region members stage in the
    // save root outside strict scans when the original suffix is chunks/region.
    // Other spellings retain standalone behavior. Recognition performs no filesystem
    // I/O; relocation preserves symlinks followed by parent components in that prefix.
    static std::filesystem::path region_staging_path(const std::filesystem::path& destination);

    // Deterministic test seam for failure-atomic LMR1 rewrites. When armed,
    // the next region write stops after its unique temporary file has been
    // durably flushed, immediately before the atomic replacement of the live
    // path. The write reports failure and removes the temporary file. This is
    // process-global and must only be used by single-threaded persistence
    // tests.
    static void set_interrupt_before_region_replace_for_testing(bool enabled);

    // Test seam for POSIX directory flushes: the next flush after `flushes_to_skip`
    // successful ones fails once, then the seam disarms. A negative value disarms it.
    // Flushes covered include ancestor entries for every replacement, publication
    // and removal directories (including already-absent files on retries); Windows
    // builds never consult it. Process-global; single-threaded persistence tests only.
    static void set_directory_flush_failure_for_testing(int flushes_to_skip);

    // Writes `bytes` to `destination` with the same durability contract as an LMR1
    // region rewrite: the parent directory is created, a unique temporary file in
    // the destination directory is flushed to stable storage, and it atomically
    // replaces the destination. On POSIX the entry of every ancestor directory is
    // flushed on every call, so a retry after a failed flush repeats the missing
    // flushes. A failed or interrupted write (including the interrupt-before-replace
    // test seam above) removes the temporary file; the destination is then the
    // previous complete file, or on POSIX the new complete file when only the final
    // directory flush failed, never a partial file. Used for derived files that live
    // beside the save, such as the far authority overlay. Before every write,
    // reclaim abandoned staging. All process writers serialize through cleanup
    // and replacement, independent of destination spelling. Independently launched
    // processes sharing a destination are outside this ownership contract.
    // With a creation journal, the parent must already be owned. Temporary and
    // published files remain journal-owned on failure until writers drain and rollback runs.
    static bool write_file_durably(const std::filesystem::path& destination,
                                   const std::string& bytes,
                                   std::vector<std::string>* errors = nullptr,
                                   CreatedWorldArtifacts* artifacts = nullptr);

    // Create a new file with checked, atomic no-replace publication. An occupied
    // entry (including a dangling symlink) is refused without changing its bytes.
    // All in-process writers share the same ownership and staging cleanup.
    static bool create_file_durably(const std::filesystem::path& destination,
                                    const std::string& bytes,
                                    std::vector<std::string>* errors = nullptr);

    // Rewrite and rename a parsed file under process save ownership. Refuse an
    // occupied distinct destination; publication to a missing destination uses
    // an atomic no-replace operation. Recheck expected source bytes before any
    // publication. Same-file/case/path aliases and hard links are supported.
    // Failed source removal rolls back a newly created destination when possible;
    // alias replacement and post-unlink flush failures may leave the complete new
    // file visible, as with write_file_durably's final-directory-flush failures.
    static bool rename_file_durably(const std::filesystem::path& source,
                                    const std::filesystem::path& destination,
                                    const std::string& expected_bytes,
                                    const std::string& bytes,
                                    std::vector<std::string>* errors = nullptr);

    // Best-effort cleanup of abandoned temporary siblings only. Session saves use
    // this before validating optional authority that can itself be invalid.
    static void reclaim_file_staging(const std::filesystem::path& destination);

    // Retires a neutral optional record and reclaims abandoned staging without
    // creating directories. POSIX flushes the parent even on an already-absent
    // retry. Uses the same synchronization as durable writes.
    static bool remove_file_and_staging(const std::filesystem::path& destination,
                                        std::vector<std::string>* errors = nullptr);

    // Count explicit drains alongside waits for save ownership and indexed publication.
    class WriterWait {
    public:
        WriterWait();
        ~WriterWait();
        WriterWait(const WriterWait&) = delete;
        WriterWait& operator=(const WriterWait&) = delete;
    };
    static std::size_t waiting_save_writers();

    // Called after ledger staging and ownership are flushed, before replacement. Returning
    // false fails the write and cleans up; a test subprocess may terminate here
    // to leave real crash debris. Install/clear while no writers are running.
    // The hook runs while save ownership is held; nullptr disables it.
    static void set_before_active_regions_replace_for_testing(bool (*hook)());

    // --- S4 durable primitives (SaveTransaction and flag-on writers) ---
    // Writes bytes beside `staging` (or destination when empty), then atomically replaces
    // destination and flushes its directory. A supplied staging parent must exist on the same
    // filesystem. Fires the snapshot step hook "before-replace"/"after-replace". Binary, no newline
    // translation.
    static bool durable_write_file(const std::filesystem::path& destination,
                                   const std::string& bytes,
                                   std::vector<std::string>* errors = nullptr,
                                   const std::filesystem::path& staging = {},
                                   std::array<std::uint64_t, 3>* published_identity = nullptr);
    using ArtifactIdentity = std::array<std::uint64_t, 3>;
    // Versioned journal records append through one verified handle; total control bytes stay
    // within kMaxSnapshotIndexBytes, retaining rollback_reserve bytes for recovery.
    // Empty expected identity requests exclusive creation.
    // An optional observation describes only an appended commit's final successful flush,
    // using volume metadata from that same handle. Initial publication supplies no observation.
    // Cached callers supply exact expected_bytes (bounded by kMaxSnapshotIndexBytes),
    // compared through the writable handle before truncation or append. A nonzero
    // version additionally requires those bytes and matching handle metadata.
    // The version is replaced from the bound object after the delimiter flush;
    // Windows retains an attribute-only handle across writer close for settled timestamps.
    // Zero means unavailable or failed (including initial publication); readers must reload.
    static bool append_journal_record(const std::filesystem::path& path,
                                      const std::string& record,
                                      ArtifactIdentity& identity,
                                      std::vector<std::string>* errors,
                                      std::size_t rollback_reserve = 0,
                                      detail::NamespaceFlushObservation* observation = nullptr,
                                      std::array<std::uint64_t, 8>* version = nullptr,
                                      const std::string* expected_bytes = nullptr);
    // Recovery discards a torn multi-record append by truncating the owned journal to its
    // valid prefix. The bound object must still have expected_size bytes, keep must be a
    // nonzero offset inside them, and the shortened file is flushed before success.
    static bool truncate_journal_tail(const std::filesystem::path& path,
                                      const ArtifactIdentity& expected,
                                      std::uint64_t expected_size,
                                      std::uint64_t keep,
                                      std::vector<std::string>* errors);
    // Recovery operations require the recorded object, including at the destructive operation.
    // A file with more than max_links names is reported as neither identified nor missing.
    // Optional stable volume metadata comes from that same inspected handle; zero is unknown.
    static bool artifact_identity(const std::filesystem::path& path,
                                  ArtifactIdentity& identity,
                                  bool& missing,
                                  bool directory = false,
                                  unsigned max_links = std::numeric_limits<unsigned>::max(),
                                  detail::StableVolumeIdentity* stable_volume = nullptr);
    // Caller owns publication; this inspection does not reacquire the file's read lock.
    static bool artifact_version(const std::filesystem::path& path,
                                 std::array<std::uint64_t, 8>& version,
                                 bool& missing);
    // Nondestructively isolate a receipt-inventoried directory in the same parent.
    // Both identities are checked on bound no-reparse handles; never replace a name.
    static bool retain_owned_directory(const std::filesystem::path& source,
                                       const std::filesystem::path& destination,
                                       const ArtifactIdentity& identity,
                                       const ArtifactIdentity& parent_identity,
                                       std::vector<std::string>* errors);
    // A supplied known stable volume must also match the handle used for removal.
    // Windows refuses a supplied unknown identity; callers retain its receipt.
    static bool remove_owned_entry(const std::filesystem::path& path,
                                   const ArtifactIdentity& identity,
                                   std::vector<std::string>* errors,
                                   bool directory = false,
                                   const BoundPublicationStage* stage = nullptr,
                                   const detail::StableVolumeIdentity* stable_volume = nullptr);
    static bool prepare_restoration(const std::filesystem::path& staging,
                                    const std::string& bytes,
                                    std::filesystem::path& temp,
                                    ArtifactIdentity& identity,
                                    std::vector<std::string>* errors);
    // Receipt-backed replacement verifies retired_volume on the final deletion handle.
    static bool publish_restoration(const std::filesystem::path& temp,
                                    const std::filesystem::path& destination,
                                    const ArtifactIdentity& expected,
                                    const ArtifactIdentity& incoming,
                                    std::vector<std::string>* errors,
                                    const BoundPublicationStage* source_stage = nullptr,
                                    const BoundPublicationStage* retired_stage = nullptr,
                                    const detail::StableVolumeIdentity* retired_volume = nullptr);
    // Complete a matching or newly published restoration before advancing rollback.
    // Rebinds the recorded identity; Windows retries its writable-handle flush, POSIX
    // repeats all four relevant parent barriers. Failure retains the recovery journal.
    // Replay companions may retain other names; snapshot restorations require one link.
    static bool complete_restoration(const std::filesystem::path& destination,
                                     const ArtifactIdentity& expected,
                                     const std::array<std::filesystem::path, 4>& parents,
                                     std::vector<std::string>* errors,
                                     unsigned max_links = 1);
    // Unlinks `path` when it exists (a missing file is success) and flushes the parent directory.
    // Fires "before-delete"/"after-delete".
    static bool durable_remove(const std::filesystem::path& path,
                               std::vector<std::string>* errors = nullptr);
    // fsync of a directory (no-op success where the platform cannot open directories).
    static bool durable_flush_directory(const std::filesystem::path& directory,
                                        std::vector<std::string>* errors = nullptr);
    // Number of region record payload compressions since process start.
    static std::uint64_t record_compression_count_for_testing();
    // Number of lod-0 chunk record payload decodes since process start.
    static std::uint64_t chunk_record_decode_count_for_testing();
    // Calling-thread cumulative work. Take differences within one save worker boundary;
    // parallel encoders contribute their plain per-record counts after joining.
    [[nodiscard]] static SaveWorkCounts work_counts();
    // Process-local fence for deferred cold reads across a continuing session.
    [[nodiscard]] static std::uint64_t publication_revision() noexcept;
    // Number of region lod-0 fingerprints hashed (not reused from identical bytes) since
    // process start.
    static std::uint64_t region_fingerprint_count_for_testing();
    // Full-container reads, excluding fresh manifest/requested-record checks.
    static std::uint64_t region_read_count_for_testing();
    // Validation decodes the calling thread's world-read scope currently holds for a later
    // retaining read, and their accounted bytes. The byte bound applies process-wide.
    static std::size_t pending_chunk_admission_count_for_testing();
    static std::size_t pending_chunk_admission_bytes_for_testing();
    static void set_pending_chunk_admission_byte_limit_for_testing(std::size_t bytes);
    // Compares the admitted-check entry of every lod-0 record in a region file with a fresh
    // decode of that record (which advances the decode counter). False when the file is
    // unreadable.
    struct AdmittedChunkRecordAudit {
        std::size_t records = 0;
        std::size_t admitted = 0;
        std::size_t mismatched = 0;
    };
    static bool audit_admitted_chunk_records_for_testing(const std::filesystem::path& region_file,
                                                         AdmittedChunkRecordAudit& audit);

    // Validates one snapshot member and computes its index fingerprint (MemberDigestFn-compatible).
    // Region files hash their lod-0 record stream and are reported absent when they hold no lod-0
    // record; every other member hashes its raw bytes after a format check.
    static bool member_digest(const std::filesystem::path& save_dir,
                              std::string_view relative_path,
                              MemberDigest& out,
                              std::string& error);
    // The same validation for a cancellable caller: a requested stop is checked before each
    // further file is opened and is reported as a failure.
    static bool member_digest_cancellable(const std::filesystem::path& save_dir,
                                          std::string_view relative_path,
                                          MemberDigest& out,
                                          std::string& error,
                                          const std::stop_token& stop);
    // Durable single-member writers for flag-on GameSession members (plants, energy). They join the
    // active transaction for save_dir, else run an implicit one when the directory is indexed, else
    // just replace the file durably. An outer transaction must already protect the member.
    // relative_path must satisfy member_path_allowed.
    static bool write_member_bytes(const std::filesystem::path& save_dir,
                                   std::string_view relative_path,
                                   const std::string& bytes,
                                   std::vector<std::string>* errors = nullptr);
    static bool remove_member(const std::filesystem::path& save_dir,
                              std::string_view relative_path,
                              std::vector<std::string>* errors = nullptr);
    // Shares cold validation decodes with the read that adopts them during one world open.
    // Nested scopes join the outer scope; no mutable adopted chunks remain cached.
    class WorldReadScope {
    public:
        WorldReadScope();
        ~WorldReadScope();
        WorldReadScope(const WorldReadScope&) = delete;
        WorldReadScope& operator=(const WorldReadScope&) = delete;

    private:
        bool m_owner = false;
    };

    // One isolated restore, from admission through the retaining world read. The checkpoint
    // and its member strings must stay alive and immutable until the scope ends.
    class CheckpointReadScope {
    public:
        CheckpointReadScope(std::string_view plants, std::string_view creatures);
        ~CheckpointReadScope();
        CheckpointReadScope(const CheckpointReadScope&) = delete;
        CheckpointReadScope& operator=(const CheckpointReadScope&) = delete;

        // Throws on invalid input. Returns the decoded size to charge to the transfer.
        [[nodiscard]] std::size_t
        add_chunk(ChunkID id, bool owned, std::string_view payload, std::size_t remaining);
        [[nodiscard]] bool save_chunks(const std::filesystem::path& directory,
                                       std::vector<std::string>* errors);

    private:
        WorldReadScope m_reads;
        std::unique_ptr<detail::CheckpointInputs> m_data;
    };

    // Thread-local per-save facts. While live for a directory, validate_save / has_world_save /
    // has_chunk_snapshot reuse the first load_world result instead of decoding the world again, and
    // post-commit actions (dirty-flag clearing) are deferred until the owning transaction commits.
    class PreparedWorldWrite;
    class SaveFactsScope {
    public:
        explicit SaveFactsScope(const std::filesystem::path& save_dir);
        SaveFactsScope(const SaveFactsScope&) = delete;
        SaveFactsScope& operator=(const SaveFactsScope&) = delete;
        ~SaveFactsScope();
        static SaveFactsScope* active_for(const std::filesystem::path& save_dir);
        // First call decodes the world once; later calls return the cached verdict.
        bool validate(std::vector<std::string>* errors);
        const FarEditInventory& far_edits() const {
            return m_far_edits;
        }
        void defer_until_commit(std::function<void()> action);
        // Runs and clears the deferred actions (after a successful commit).
        void run_deferred();
        // Drops the deferred actions (rollback).
        void discard_deferred();
        void invalidate_presence_facts();
        // Cached presence is diagnostic only; callers validate before consulting it.
        [[nodiscard]] bool presence_known() const {
            return m_presence_known;
        }
        [[nodiscard]] bool snapshot_present() const {
            return m_snapshot_present;
        }
        [[nodiscard]] bool chunk_snapshot_present() const {
            return m_chunk_snapshot_present;
        }

    private:
        std::filesystem::path m_save_dir;
        friend class WorldSaveService;
        friend class PreparedWorldWrite;
        FarEditInventory m_far_edits;
        SaveFactsScope* m_previous = nullptr;
        bool m_validated = false;
        bool m_validated_ok = false;
        std::vector<std::string> m_diagnostics;
        bool m_presence_known = false;
        bool m_snapshot_present = false;
        bool m_chunk_snapshot_present = false;
        std::vector<std::function<void()>> m_deferred;
    };
    // Preparation retains process save ownership through publication or destruction.
    // Inputs must remain stable while preparing; publication reuses compressed records.
    // Publication consumes the preparation, including on failure.
    // dirty_only selects every resident chunk in a dirty region, and no others.
    class PreparedWorldWrite {
    public:
        PreparedWorldWrite();
        ~PreparedWorldWrite();
        PreparedWorldWrite(const PreparedWorldWrite&) = delete;
        PreparedWorldWrite& operator=(const PreparedWorldWrite&) = delete;
        bool prepare(const WorldStreamingState& state,
                     const std::filesystem::path& save_dir,
                     bool dirty_only,
                     std::vector<std::string>* errors = nullptr);
        bool publish(std::vector<std::string>* errors = nullptr,
                     std::size_t* regions_written = nullptr);

    private:
        struct Data;
        std::unique_ptr<Data> m_data;
    };
    static bool admit_metadata_bytes(const std::string& bytes,
                                     std::vector<std::string>* errors = nullptr);
    static bool prepare_plant_entities(const Ecs::EntityRegistrySnapshot& snapshot,
                                       std::string& bytes,
                                       std::vector<std::string>* errors = nullptr);

    // Serializes the full streaming state into the save directory, creating
    // intermediate directories as needed. Returns false (with diagnostics in
    // errors when provided) if the snapshot could not be written.
    bool save_world(const WorldStreamingState& state,
                    const std::filesystem::path& save_dir,
                    std::vector<std::string>* errors = nullptr) const;

    // Loads a previously saved snapshot into state. A missing snapshot file is
    // a clean miss (fresh world): returns false WITHOUT appending an error.
    // Malformed or unreadable snapshots return false with diagnostics.
    // regional_water explicitly opts into column migration; inventory collection
    // alone preserves the legacy per-chunk layout. Validation never migrates.
    bool load_world(WorldStreamingState& state,
                    const std::filesystem::path& save_dir,
                    std::vector<std::string>& errors,
                    const std::stop_token& stop = {},
                    const std::unordered_set<ChunkID>* retain_chunks = nullptr,
                    std::vector<IVec3>* authoritative_inventory = nullptr,
                    std::size_t* decoded_chunk_count = nullptr,
                    bool regional_water = false,
                    luminumbra::ai::CreatureSnapshot* creatures = nullptr,
                    SimulationPendingState* pending = nullptr) const;

    // Deterministic hash of the streaming state, reusing the persistence hash
    // machinery (fnv1a_64 over the canonical snapshot bytes). Format
    // independent: computed over the in-memory snapshot, never file bytes.
    // Supply the live cursor or the validated cursor restored from world metadata.
    // Chunk-only legacy fixtures use the zero default.
    std::string world_hash(const WorldStreamingState& state,
                           std::uint64_t water_sim_cursor = 0) const;

    // Incremental writes: only region files containing
    // at least one dirty chunk are rewritten (all in-memory chunks of those
    // regions are refreshed; records of chunks absent from memory and far-LOD
    // tile records are preserved verbatim). Dirty flags of the saved chunks
    // are cleared after a successful write unless acknowledge_dirty is false;
    // composite saves then acknowledge only after every sibling writer succeeds.
    // With no dirty chunks nothing is written and saved stays false.
    // Before writing, validation reads the whole
    // existing save to refuse obsolete, mixed-format, or corrupt durable data.
    WorldSaveDirtyReport save_dirty_chunks(WorldStreamingState& state,
                                           const std::filesystem::path& save_dir,
                                           std::vector<std::string>* errors = nullptr,
                                           bool acknowledge_dirty = true) const;

private:
    friend class SaveTransaction;
    static bool initialize_plant_member(SaveTransaction& transaction,
                                        const std::filesystem::path& save_dir,
                                        std::vector<std::string>* errors,
                                        CreatedWorldArtifacts* artifacts);
    bool load_world_impl(WorldStreamingState& state,
                         const std::filesystem::path& save_dir,
                         std::vector<std::string>& errors,
                         const std::stop_token& stop,
                         const std::unordered_set<ChunkID>* retain_chunks,
                         bool regional_water,
                         std::vector<IVec3>* authoritative_inventory,
                         std::size_t* decoded_chunk_count,
                         bool catalog_only,
                         bool* payloads_verified = nullptr,
                         luminumbra::ai::CreatureSnapshot* creatures = nullptr,
                         SimulationPendingState* pending = nullptr,
                         FarEditInventory* far_edits = nullptr) const;
};

} // namespace Luminumbra::Persistence
