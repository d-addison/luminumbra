#pragma once

#include "world/StreamingBounds.h"

#include "../../../include/luminumbra/core/Types.h"
#include "../ai/CreatureBrainSystem.h" // ai::EcologyTuning (data-driven brain tuning, )
#include "../ai/CreatureCoarse.h"
#include "../ai/CreatureReproductionSystem.h" // ai::ReproductionTuning
#include "../ai/ForagingSystem.h"             // ai::ForagingParams
#include "../ai/ScavengingSystem.h"           // ai::ScavengingTuning
#include "../ai/ScentFieldGates.h"
#include "../ai/ThirstSystem.h"          // ai::ThirstTuning
#include "../ai/WildlifeFoliageSystem.h" // ai::WildlifeFoliageTuning (full-control)
#include "../body/BodyContinuation.h"
#include "../body/BodyOwners.h"
#include "../body/BodyStep.h"
#include "../body/MediumView.h"
#include "../components/CoreComponents.h"
#include "../components/PlantComponents.h"
#include "../core/SimulationClock.h"
#include "../core/SystemConfig.h"
#include "../fields/FieldPageState.h"
#include "../fields/SimulatedTraceField.h"
#include "../game/KitItemPlacement.h" // pinned kit part -> game item join for ground placement
#include "../game/LiveCombat.h"
#include "../mods/PackageIdentity.h"
#include "../persistence/SaveWorkCounts.h"
#include "../simulation/SimBudgetTelemetry.h"
#include "../simulation/SimulationEventBus.h"
#include "../systems/DestructionSystem.h"
#include "../systems/PollinationSystem.h"
#include "../systems/RegionalFieldSource.h"
#include "ActiveRegionLedger.h"
#include "ExploredAreaRecord.h"
#include "GroundObjectStore.h"
#include "GrownTrunks.h"
#include "PlaceDiscovery.h"
#include "SessionModule.h"
#include "TerrainPresetLoader.h"
#include "WorldClock.h"
#include "WorldMetadata.h"
#include "entt/entity/registry.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Luminumbra::Containers {
struct ContainerTables;
struct ContainerRecord;
class ItemTraitsTable;
} // namespace Luminumbra::Containers

namespace Luminumbra::World {
class FarWorldAuthorityProducer;
struct PlayerAvatar;
struct PlayerAvatarOwnerState;
struct PhysicsOwnerState;
struct FarWorldAuthorityConfig;
class RockField;
class SceneSolids;
} // namespace Luminumbra::World

namespace Luminumbra::Ecs {
struct EntityRegistrySnapshot;
} // namespace Luminumbra::Ecs

namespace Luminumbra::Persistence {
class CreatedWorldArtifacts;
struct AuthorityCaptureResult;
struct OwnerContinuation;
enum class AuthorityCaptureParts;
enum class AuthoritySubHashMask : std::uint16_t;
struct AuthorityHashWork;
struct AuthorityRuntimeHashes;
} // namespace Luminumbra::Persistence

namespace luminumbra::game {
struct BipedPolicy;
class BipedRoster;
} // namespace luminumbra::game
namespace luminumbra::fields {
class EnergyFieldState; //  (): the stateful energy layer
}
namespace Luminumbra::scripting {
class LuaState;
}

namespace luminumbra::ai {
class ScentField;
class DistantPolicy;
struct NearWater;
using FindWater = std::function<std::optional<NearWater>(float x, float z)>;
class CreatureSpeciesRegistry; // per-world species definition table
} // namespace luminumbra::ai

namespace luminumbra::foliage {
struct FarmingController;
class PlantTerrainCache;
class SoilGrid;       // soil nutrient field (systems/SoilNutrientSystem.h)
class IrrigationGrid; // soil-moisture field (systems/IrrigationSystem.h)
} // namespace luminumbra::foliage

namespace Luminumbra {
class JobSystem;

namespace Systems {
class SHIELD_WorldSystem;
struct TerrainGenParams;
class PhysicsSystem;
class WaterSystem;
enum class WindLayer : int;
struct WeatherSample;
class WindFieldSystem;
class WeatherSystem;
struct WeatherSchedule;
class AetherFieldSystem;
} // namespace Systems
} // namespace Luminumbra

namespace luminumbra::sim {
struct WeatherEventState; //  (): the epoch-schedule POD (WeatherEventSystem.h)
}

namespace Luminumbra::World {
struct PropCatalog;
}

namespace Luminumbra::world {

// Session reads must not hand out unannounced edits to existing ownership
// data. Construction emits on_construct, patch and replace emit on_update.
// Engine systems taking entt::registry& still use the same pools and signals.
class SessionRegistry final : public entt::registry {
    using entt::registry::group;
    using entt::registry::group_if_exists;

    template<class T>
    static constexpr bool indexed = std::is_same_v<T, Components::TransformComponent> ||
                                    std::is_same_v<T, Components::PlantRegionComponent> ||
                                    std::is_same_v<T, Components::PlantGrowthComponent>;

    template<class T>
    using Read = std::conditional_t<indexed<T>, const T, T>;

public:
    template<class... T>
    decltype(auto) get(entt::entity entity) {
        return entt::registry::get<Read<T>...>(entity);
    }
    template<class... T>
    decltype(auto) get(entt::entity entity) const {
        return entt::registry::get<T...>(entity);
    }
    template<class... T>
    auto try_get(entt::entity entity) {
        return entt::registry::try_get<Read<T>...>(entity);
    }
    template<class... T>
    auto try_get(entt::entity entity) const {
        return entt::registry::try_get<T...>(entity);
    }
    template<class T, class... Args>
    decltype(auto) get_or_emplace(entt::entity entity, Args&&... args) {
        if constexpr (indexed<T>) {
            return std::as_const(
                entt::registry::get_or_emplace<T>(entity, std::forward<Args>(args)...));
        } else {
            return entt::registry::get_or_emplace<T>(entity, std::forward<Args>(args)...);
        }
    }
    template<class T>
    decltype(auto) storage() {
        if constexpr (indexed<T>) {
            return std::as_const(entt::registry::storage<T>());
        } else {
            return entt::registry::storage<T>();
        }
    }
    template<class T>
    decltype(auto) storage() const {
        return entt::registry::storage<T>();
    }
    template<class... T, class... Exclude>
    auto view(entt::exclude_t<Exclude...> excluded = entt::exclude<Exclude...>) {
        return entt::registry::view<Read<T>...>(excluded);
    }
    template<class... T, class... Exclude>
    auto view(entt::exclude_t<Exclude...> excluded = entt::exclude<Exclude...>) const {
        return entt::registry::view<T...>(excluded);
    }
};

class DrinkingPlaces;
class RegionConsumerGate;
struct Hearth;
class Hearths;
class LooseProps;
class BodyHealthModule;
class HunterAttacks;
class BodyNeedsModule;
class BodyPacks;
class SessionPlayers;
struct Resident;
class WorldContainers;
enum class SessionActionResult : std::uint8_t;
class ThrownItems;
struct ThrownItem;

struct OwnerContinuationOptions {
    bool owner_continuation = false;
    // Explicit isolated biped selection. A null plan keeps the legacy driver.
    std::shared_ptr<const luminumbra::body::ContinuationPlan> body_plan{};
};

struct WorldConfigValidationResult {
    bool ok = false;
    std::filesystem::path preset_path;
    std::vector<std::string> errors;
};

// Selection counters for one runtime save pass. chunks_saved retains the selected
// chunk count when writing is requested; work measures actual chunk serialization,
// region rewrites (including siblings), compression and validation, even on refusal.
struct WorldStateSaveReport {
    std::size_t chunks_total = 0;
    std::size_t chunks_dirty = 0;
    std::size_t chunks_saved = 0;
    bool saved = false;
    Persistence::SaveWorkCounts work{};
};

// Caller-owned, additive observations inside TickSimulation. No clock data
// survives in the session or participates in simulation decisions.
struct SimulationTickTiming {
    double physics_ms = 0.0;
    double body_step_ms = 0.0;
    double water_ms = 0.0;
};

struct PersistenceStatus {
    std::size_t parked_count = 0;
    std::size_t parked_bytes = 0;
    std::int64_t oldest_parked_tick = -1;
    std::int64_t last_save_tick = -1;
    double last_save_ms = 0.0;
    std::uint32_t failures = 0;
    bool save_requested = false;
};

namespace body = ::luminumbra::body;

// What a game adds to the engine's defaults for one session. An empty package is the
// composed layout with no extra configuration.
struct GamePackage {
    std::filesystem::path config; // empty: no configuration layer
    WorldgenContentRoots content_roots;
};

class GameSession : public Systems::RegionalFieldSource, public SessionModuleHost {
public:
    // Test overrides for individual authority consumers. Production selects the
    // negotiated regional profile; these overrides are never shipping settings.
    struct AuthorityProfileOptions {
        bool regional_water = false;
        bool simulation_host_integration = false;
        bool elapsed_consumers = false;
    };

    // Selects the test-only opt-in constructor below.
    struct AuthorityProfileTestOnly {
        explicit AuthorityProfileTestOnly() = default;
    };

    GameSession();
    // Link boundary: this constructor is DEFINED only in
    // test/common/GameSessionAuthorityProfileTestSeam.cpp, which is compiled into test
    // executables and never into a src/ library. A runtime, client, server or replay
    // binary that names it fails to link. Only the default production profile is
    // negotiated; partial profiles remain confined to regression tests.
    GameSession(const AuthorityProfileOptions& authority_profile, AuthorityProfileTestOnly);
    explicit GameSession(const OwnerContinuationOptions& options);
    // Internal owner-thread binding. The roster outlives the session; capture occurs
    // between ticks, before dispatching persistence work. IDs are ascending and contiguous.
    void ConfigureOwnerContinuation(const std::vector<World::PlayerAvatar>& avatars,
                                    std::uint32_t expected_count,
                                    bool moving_anchor,
                                    bool water_smoke);
    void SetOwnerContinuationAnchor(const Vec3& origin, const Vec3& anchor, std::uint64_t tick);
    // A hosted save writes membership with the avatars. An empty result refuses the save.
    // Clear the callback to remove earlier membership.
    void SetSessionRecord(std::function<std::string()> record);
    // Const owner-thread diagnostic using the same bounded capture as explicit saves.
    // Refusal leaves bytes unchanged; call only between completed simulation ticks.
    bool CaptureOwnerContinuation(std::string& bytes, std::string* refusal = nullptr) const;
    const Persistence::OwnerContinuation* RestoredOwnerContinuation() const;
    // Runner boot reserves this storage through SetReplicatedSimulationAnchors.
    void SetOwnerContinuationSimulationAnchors(std::span<const Vec3> anchors);
    // World reloads clear the reserved storage; the runner reserves it again before reuse.
    bool ReplicatedSimulationAnchorsReserved(std::size_t count) const {
        return m_replicatedSimulationAnchors && m_replicatedSimulationAnchors->capacity() >= count;
    }

    ~GameSession();

    // Initialize a new world with the given parameters. Refusal before adoption
    // preserves the current world and its save eligibility, including fatal state.
    // customPresetJson (optional): a fully-resolved preset JSON (base preset + create-world
    // customize overrides). When provided it is written into THIS world's own save dir
    // (worlds/saves/<id>/preset.json) and used for generation, so the world is self-contained and
    // copyable — no global custom-preset files, no dangling references. worldType still records the
    // base preset name (provenance + asset validation). When null, the named preset is used.
    bool CreateWorld(const std::string& name,
                     const std::string& seed,
                     const std::string& worldType,
                     const std::string* customPresetJson);
    // Staged entry retains the journal until activation or drained rollback.
    bool CreateWorld(const std::string& name,
                     const std::string& seed,
                     const std::string& worldType,
                     const std::string* customPresetJson,
                     Persistence::CreatedWorldArtifacts& artifacts);
    // Replay must preserve omitted historical selectors and their identity bytes.
    // A required content identity is checked before directory creation or live-world replacement.
    bool CreateWorld(const std::string& name,
                     const std::string& seed,
                     const std::string& worldType,
                     const std::string* customPresetJson,
                     TerrainPresetUse presetUse,
                     const std::string& requiredPresetContentHash = {});
    // 3-arg overload (named-preset path). Kept as a distinct overload — not a default arg — so
    // translation units compiled against the prior header still resolve a real symbol.
    bool
    CreateWorld(const std::string& name, const std::string& seed, const std::string& worldType) {
        return CreateWorld(name, seed, worldType, nullptr);
    }

    // Menu scenery has no save directory and never appears in the player catalog.
    bool CreateTransientWorld(const std::string& name,
                              const std::string& seed,
                              const std::string& worldType);
    // As above, from an inline preset when one is given.
    bool CreateTransientWorld(const std::string& name,
                              const std::string& seed,
                              const std::string& worldType,
                              const std::string* customPresetJson);

    // Load an existing world from disk. Catalog/preset preflight refusals preserve
    // the current world and save eligibility. Snapshot reader refusals clear
    // resident chunks and disable saving without publishing staged members.
    bool LoadWorld(const std::string& worldId);
    // Read a caller-owned immutable save snapshot. Keep it alive until the next successful
    // canonical save or world replacement: region freezes also read its durable directory.
    // Runtime content and subsequent persistence retain this session's configured roots.
    bool LoadWorldFrom(const std::string& worldId, const std::filesystem::path& save_root);

    using RockFieldSource = std::function<std::shared_ptr<const World::RockField>(
        const Systems::SHIELD_WorldSystem& world)>;
    using SceneSolidSource =
        std::function<std::shared_ptr<World::SceneSolids>(const Systems::SHIELD_WorldSystem&)>;
    // Copy on the owner thread, then prepare without reading any live session.
    // The opaque result owns all admitted input; cancellation never adopts it.
    struct WorldPreparationOptions {
        std::string root_path;
        // Reading a private snapshot must not retarget subsequent persistence.
        std::filesystem::path save_root;
        std::filesystem::path configured_save_root;
        std::vector<std::filesystem::path> required_assets;
        // Owner-thread snapshot for state-only loads; candidate opens derive their own set.
        std::vector<IVec3> wanted_chunks;
        RegionSchedulerConfig ledger_config;
        std::optional<RegionSchedulerConfig> scheduler_override;
        std::shared_ptr<const Systems::WeatherSchedule> weather_schedule;
        Vec3 energy_anchor{};
        std::uint64_t simulation_tick = 0;
        std::uint64_t world_revision = 0;
        bool active_regions = true;
        bool regional_water = true;
        bool aether_state = false;
        bool job_system_available = false;
        bool transient_creation = false;
        bool hunters_attack = true;
        bool owner_continuation = false;
        std::shared_ptr<const body::ContinuationPlan> body_plan{};
        std::string body_identity{};
        std::string saved_preset_checksum{};
        std::uint32_t owner_world_seed = 0;
        std::shared_ptr<const Systems::TerrainGenParams> owner_terrain;
        // The world's recorded spawn point (eye position), when it has one. A start the preset
        // derives by search is read from here, so these samplers see the start the world was
        // saved with and not a fresh search.
        std::optional<Vec3> owner_spawn_point;
        std::string owner_preset_identity;
        std::optional<std::uint32_t> owner_roster_count;
        bool owner_moving_anchor = false;
        bool owner_water_smoke = false;
        // Definition and item tables the container member is validated against.
        std::shared_ptr<const Containers::ContainerTables> container_tables;
        std::shared_ptr<const luminumbra::game::ItemCatalogue> items;
        RockFieldSource rock_fields{};
        SceneSolidSource scene_solids{};
        bool rock_kit_required = false;
        Destruction::FractureLibrary fractures{};
        WorldgenContentRoots content_roots{};
        ComponentRegistry components{};
    };
    struct WorldPreparation;
    WorldPreparationOptions CaptureWorldPreparationOptions() const;
    static std::shared_ptr<WorldPreparation>
    PrepareWorldLoad(const WorldPreparationOptions& options,
                     const std::string& world_id,
                     const std::stop_token& stop = {});
    // Initial snapshot restoration into a newly created, paused world, with its
    // default energy state. Adoption refuses if that world's revision changed.
    static std::shared_ptr<WorldPreparation>
    PrepareWorldState(const WorldPreparationOptions& options,
                      const std::filesystem::path& save_directory,
                      const std::stop_token& stop = {});
    static std::shared_ptr<WorldPreparation>
    PrepareWorldCreation(const WorldPreparationOptions& options,
                         const std::string& name,
                         const std::string& seed,
                         const std::string& world_type,
                         const std::string* custom_preset,
                         TerrainPresetUse preset_use = TerrainPresetUse::NewWorld,
                         const std::string& required_identity = {},
                         const std::stop_token& stop = {});
    static std::string WorldPreparationError(const WorldPreparation& prepared);
    bool AdoptPreparedWorld(const std::shared_ptr<WorldPreparation>& prepared,
                            Persistence::CreatedWorldArtifacts* artifacts = nullptr);

    // Changes when create/load invalidates or releases the previous world, including a
    // replacement that subsequently fails. Preflight refusal preserves it.
    std::uint64_t WorldRevision() const {
        return m_worldRevision;
    }

    // Explicit owner-thread opt-in for bounded source capture. A transient world
    // needs the directory of the checkpoint that it was restored from. Attachment refuses
    // unpublished streaming work; successful world replacement retires the binding.
    bool EnableFarWorldAuthorityProducer(const World::FarWorldAuthorityConfig& config,
                                         std::string& error);
    World::FarWorldAuthorityProducer* GetFarWorldAuthorityProducer();
    struct FarCaptureBinding {
        std::shared_ptr<World::FarWorldAuthorityProducer> producer;
        std::shared_ptr<const Systems::SHIELD_WorldSystem> world;
        std::uint64_t world_revision = 0;
        std::uint64_t epoch = 0;
        // Owner-thread lifetime diagnostic; readiness remains capture_status().
        // Retirement is permanent even if owners survive.
        bool current() const;
    };
    // Owner-thread acquisition at a simulation boundary. Both pointers own their
    // objects; pass them together with epoch to retained session capture.
    FarCaptureBinding AcquireFarWorldCaptureBinding() const;
    // Boundary-only mode refreshes saved authority and fences worker publication;
    // an attached render controller then exclusively owns incremental capture.
    // False means reads remain fenced by an enclosing save or paused owner.
    // A delegated controller can take responsibility for the streaming wait.
    // It must drain before starting a source copy, including queued successors.
    bool PumpFarWorldAuthorityCapture(bool prepare_only = false,
                                      bool* stream_wait_requested = nullptr);
    void FenceFarWorldAuthorityReads(bool paused);

    // Save current persistent state and metadata, including captured spawn changes.
    bool SaveWorld();
    // Read-only destination preset/identity check, before any save writes or acknowledgements.
    [[nodiscard]] bool SavedPresetCompatible(const std::filesystem::path& save_dir) const;

    // --- Runtime world-state persistence ---
    // Persists streamed chunk voxel state under the canonical world save dir
    // (worlds/saves/<world_id>). Only dirty chunks trigger chunk snapshot writes;
    // plants and energy persist even when no chunks are dirty. Active-region saves
    // also persist metadata; regions-disabled incremental saves reconcile the
    // presentation calendar, otherwise preserving unmarked legacy metadata bytes.
    // A save without a prior container emits a full snapshot; later writes flush through
    // WorldSaveService::save_dirty_chunks. Dirty chunks are acknowledged only after
    // chunks, plants, energy and metadata succeed. Per-file atomic writes can persist
    // partial progress on failure; metadata is saved after the required state.
    // Full snapshots and persistent active-region save-as exports include every streamed chunk
    // and commit metadata last. Pass full_snapshot=true for a complete regions-disabled export.
    // Save-as exports retain canonical dirty flags and active-region save stamps.
    // Saves and autosaves refuse pending trunk changes until the next tick admission.
    bool SaveWorldState(WorldStateSaveReport* report = nullptr);
    bool SaveWorldStateTo(const std::filesystem::path& save_dir,
                          WorldStateSaveReport* report = nullptr,
                          bool full_snapshot = false);

    // Single-flight, owner-thread API. Poll returns no value while the writer is busy
    // or idle. Explicit saves drain before observing the destination.
    // Check only when an automatic save is due. A deferral leaves the request pending.
    [[nodiscard]] bool AutosaveDeferred();
    bool StartAutosave();
    [[nodiscard]] bool AutosavePending() const;
    [[nodiscard]] bool AutosaveReady() const;
    std::optional<bool> CollectAutosave(WorldStateSaveReport& report, bool wait = false);

    // Durable residency (sim.active_regions only). All zero/false when the flag is off.
    [[nodiscard]] PersistenceStatus GetPersistenceStatus() const;
    // True when the world asked for a save (a dirty authoritative chunk hit the parked byte
    // limit) and the retry back-off after a failed save has elapsed.
    [[nodiscard]] bool PersistenceSaveRequested() const;
    void ClearPersistenceSaveRequest();
    // 0 = unlimited. Applied when the world system is wired (and immediately if it exists).
    void SetParkedBytesLimit(std::size_t bytes);
    static constexpr std::uint64_t kSaveRetryTicks = 300;
    static constexpr std::uint64_t kAutosaveTicks = 9000;
    // Periodic autosave for hosts without their own interval (the client). True once kAutosaveTicks
    // have elapsed since the last successful save (or since first observed), outside the failure
    // back-off. Always false unless sim.active_regions is on.
    [[nodiscard]] bool PersistenceAutosaveDue();

    // Loads a previously saved snapshot into the live streaming state. Must be
    // called AFTER the world systems initialize but BEFORE chunk streaming
    // generates fresh state: loaded chunks are adopted into the streaming map,
    // and generation skips chunks that already carry voxel data, so loaded
    // edits are never clobbered by regeneration. Restores the saved water window
    // cursor; absent metadata or an absent cursor resets it to zero. Malformed
    // cursors refuse before changing the live cursor. A missing snapshot is a
    // clean miss (returns true). Corrupt/incompatible snapshot refusal disables
    // saving; a tick-boundary refusal leaves the session unchanged.
    // Latest create/open diagnostic, independent of current-world save eligibility.
    const std::string& GetWorldOpenError() const {
        return m_worldOpenError;
    }
    bool LoadWorldState();
    bool LoadWorldStateFrom(const std::filesystem::path& save_dir);
    std::size_t GetLastLoadedChunkCount() const {
        return m_lastLoadedChunkCount;
    }
    // What keeping the solid trunks of planted plants up to date cost so far.
    const World::GrownTrunkTracker::Work& grown_trunk_work() const {
        return m_grownTrunks.work();
    }
    [[nodiscard]] std::size_t grown_trunk_storage_bytes() const {
        return m_grownTrunks.retained_bytes();
    }
    // Nonempty admitted snapshot state, including durable records outside initial
    // resident retention. Empty initial snapshots leave fresh-world boot enabled.
    bool RestoredWorldSnapshot() const {
        return m_restoredWorldSnapshot;
    }
    std::filesystem::path GetWorldSaveDir() const;
    std::vector<IVec3> TakeInitialChunkLoadList();

    // --- Asset-manifest split ---
    // The engine validates SIMULATION requirements only: a safe world type
    // and a readable, parseable world preset. Callers that additionally need
    // runtime assets (the CLIENT's shaders/RML/fonts) supply them as paths
    // relative to root_path; a headless host supplies none.
    static WorldConfigValidationResult
    ValidateWorldConfig(const std::string& root_path,
                        const std::string& worldType,
                        const std::vector<std::filesystem::path>& required_assets = {},
                        const std::stop_token& stop = {},
                        const WorldgenContentRoots& content_roots = {});

    // Registers the caller's required runtime assets (relative to the root
    // path) checked by CreateWorld/LoadWorld validation. The client populates
    // this with its shader/UI/font manifest before world create; the engine
    // default is empty (simulation-only validation).
    void SetRequiredClientAssets(std::vector<std::filesystem::path> relative_paths) {
        m_requiredClientAssets = std::move(relative_paths);
    }
    const std::vector<std::filesystem::path>& GetRequiredClientAssets() const {
        return m_requiredClientAssets;
    }

    struct BootSettleStats {
        std::size_t water_chunks = 0;
        std::size_t awake = 0;
        std::size_t uninited = 0;
        int iterations = 0;
        bool water_settle_skipped = false; // Loaded water was preserved throughout boot.
        // Runtime telemetry only, never hashed or saved. Counts legacy interior cells in
        // executed init/post-init passes; excludes surface preparation and residency warmup.
        // Regional boots report zero here and retain their separate regional work telemetry.
        std::uint64_t legacy_water_cells_stepped = 0;
        bool contract_ok() const {
            return uninited == 0;
        }
    };

    // Owner-thread entry only, after world/state adoption and before ticks or capture.
    // Prepares the surface, bounded residency and fresh water, then publishes authority.
    // Every fresh entry settles streaming and water, including radius-zero entry.
    // Loaded water is paused throughout; cancellation refuses entry without saving.
    bool PrepareInitialSimulation(int surface_radius,
                                  int collision_radius,
                                  const std::stop_token& stop = {});
    // The same in parts, for a client that keeps drawing. Until it has finished, nothing else may
    // advance this session. Drop unfinished steps before the world is cleared or replaced.
    Core::Steps
    PrepareInitialSimulationSteps(int surface_radius, int collision_radius, std::stop_token stop);
    // Runner variant: surface/rosters are already ready, loaded water already paused.
    // Empty anchors select spawn. Continuations skip streaming; callers resume loaded
    // water and publish authority after success. Never call from a live tick/frame.
    bool SettleInitialSimulation(const std::vector<Vec3>& anchors,
                                 BootSettleStats& stats,
                                 const std::stop_token& stop = {});

    // Get world metadata
    const WorldMetadata& GetMetadata() const {
        return m_metadata;
    }

    // Moves the spawn point once plant collisions are settled. A place inside a rock
    // or trunk becomes the nearest free ground.
    void SetSpawnPoint(const Vec3& new_spawn);

    // Get the world system for chunk generation
    Systems::SHIELD_WorldSystem* GetWorldSystem() {
        return m_worldSystem.get();
    }
    // For readers that outlive a world: empties itself when this world is replaced.
    [[nodiscard]] std::weak_ptr<const Systems::SHIELD_WorldSystem> WatchWorldSystem() const {
        return m_worldSystem;
    }
    Systems::WaterSystem* GetWaterSystem() {
        return m_waterSystem.get();
    }
    Systems::PhysicsSystem* GetPhysicsSystem() {
        return m_physicsSystem.get();
    }

    // Internal owner continuation; no save/hash/boot adoption until explicitly called.
    // Supply not-yet-restored frozen captures to reserve their body slots. Finish
    // the roster before stepping or allocating other bodies (owner-thread exclusion).
    // The singleton player carries no body allocation; restore referenced bodies
    // and their allocator first, as for avatar continuation. Refusal changes nothing.
    bool CapturePlayerOwner(World::PhysicsOwnerState& output) const;
    bool RestorePlayerOwner(const World::PhysicsOwnerState& state);
    // Restore requires the player ID to equal the next physics roster slot.
    bool CaptureAvatarOwner(const World::PlayerAvatar& avatar,
                            std::size_t physics_index,
                            World::PlayerAvatarOwnerState& output) const;
    bool RestoreAvatarOwner(const World::PlayerAvatarOwnerState& state,
                            World::PlayerAvatar& avatar,
                            std::size_t& physics_index,
                            std::span<const World::PhysicsOwnerState> remaining_frozen = {});

    // the deterministic wind field. Sim-authoritative; its cell
    // values feed the world_hash `wind` sub-hash. Constructed on world
    // create/load (pure function of the world seed); updated per fixed tick in
    // TickSimulation around the spawn/stream anchor.
    Systems::WindFieldSystem* GetWindFieldSystem() {
        return m_windFieldSystem.get();
    }
    const Systems::WindFieldSystem* GetWindFieldSystem() const {
        return m_windFieldSystem.get();
    }

    // the deterministic weather core. Sim-authoritative; its state
    // (region category + storm cells + precip field) feeds the world_hash
    // `weather` sub-hash. Constructed on world create/load (pure function of the
    // world seed); updated per fixed tick in TickSimulation AFTER the wind field
    // (it advects storm cells by the just-updated wind), around the stream anchor.
    Systems::WeatherSystem* GetWeatherSystem() {
        return m_weatherSystem.get();
    }
    const Systems::WeatherSystem* GetWeatherSystem() const {
        return m_weatherSystem.get();
    }
    // Pre-world setup: copies validated input, so callers cannot mutate session identity.
    bool SetWeatherSchedule(const Systems::WeatherSchedule& schedule);
    [[nodiscard]] const Systems::WeatherSchedule* GetWeatherSchedule() const {
        return m_weatherSchedule.get();
    }

    // the deterministic Aether scalar field. Sim-authoritative; its
    // cell values feed the world_hash `aether` sub-hash. Constructed on world
    // create/load (pure function of the world seed, uses seed+14); updated per
    // fixed tick in TickSimulation AFTER the weather core, around the stream
    // anchor, advected by the just-updated wind field.
    Systems::AetherFieldSystem* GetAetherFieldSystem() {
        return m_aetherFieldSystem.get();
    }
    const Systems::AetherFieldSystem* GetAetherFieldSystem() const {
        return m_aetherFieldSystem.get();
    }

    // live deterministic ecology substrate. Owned by the
    // authoritative simulation session and ticked only when game data opts an
    // entity into scent emission/sensing. The server hash folds the returned
    // scent sub-hash append-only after aether.
    luminumbra::ai::ScentField* GetScentField() {
        return m_scentField.get();
    }
    const luminumbra::ai::ScentField* GetScentField() const {
        return m_scentField.get();
    }
    // Live regional cell eligibility shared with the session-owned scent field.
    [[nodiscard]] bool ScentCellDue(int x, int z) const;
    // Observational eligibility work; never persisted or included in a hash.
    [[nodiscard]] std::size_t GetScentEligibilityVisits() const {
        return m_scentDueCache.query_visits();
    }
    [[nodiscard]] std::string ComputeScentSubHash() const;

    // scent/foraging GRID <-> WORLD mapping. Foraging cells are integers on the
    // ScentField, centered on the spawn anchor. The client colony spawner uses these to place a
    // nest + food at cells and to mirror each forager's authoritative cell back to a world
    // position for rendering. Pure helpers (no sim state); safe to call any time after init.
    [[nodiscard]] float ScentCellSize() const;
    [[nodiscard]] int ScentFieldCells() const;
    [[nodiscard]] int ScentWorldToCellX(float world_x) const;
    [[nodiscard]] int ScentWorldToCellZ(float world_z) const;
    [[nodiscard]] float ScentCellToWorldX(int cell_x) const;
    [[nodiscard]] float ScentCellToWorldZ(int cell_z) const;

    // Stable-ID ordered v2 plant state and the shared allocator cursor.
    [[nodiscard]] std::string ComputePlantSubHash() const;

    Systems::DestructionSystem& GetDestructionSystem() {
        return m_destruction;
    }
    const Systems::DestructionSystem& GetDestructionSystem() const {
        return m_destruction;
    }
    const entt::registry& GetRegistry() const {
        return m_registry;
    }
    SessionRegistry& GetRegistry() {
        // A caller can keep this reference and write again after any successful barrier.
        m_registryExposed = true;
        m_plantScanShared = false;
        return m_registry;
    }

    // Data-driven creature-brain tuning (energy/sleep/hunger/stamina/herd/
    // catch). Defaults to the compiled constants -> byte-identical until a caller overrides it from
    // SystemConfig sim.ecology (ai::ResolveEcologyTuning). Set once after construction.
    void ApplySystemConfig(const luminumbra::core::SystemConfig& config);
    // Register the game before opening a world. Its configuration layer goes over the last
    // ApplySystemConfig value, so call that first. A bad file, or a call while a world is
    // open, is refused and changes nothing.
    [[nodiscard]] bool SetGamePackage(const GamePackage& package, std::string& error);
    // The composed game: data/common/game/systems.json and the game's content folders below a
    // runtime root. A root without that file has no configuration layer.
    [[nodiscard]] static GamePackage ComposedPackage(const std::filesystem::path& runtime_root);
    // Configure the session as the composed game, before its world opens: the runtime defaults,
    // then the game's layer. An explicit `systems` snapshot is already complete and replaces
    // both. Returns false with an error when the game's file is refused.
    [[nodiscard]] bool RegisterComposedGame(const std::filesystem::path& runtime_root,
                                            const luminumbra::core::SystemConfig* systems,
                                            std::string& error);
    [[nodiscard]] const WorldgenContentRoots& ContentRoots() const {
        return m_contentRoots;
    }
    // The configuration most recently given to ApplySystemConfig (Defaults before any call).
    // Peers that must agree on the effective simulation configuration forward this value.
    [[nodiscard]] const luminumbra::core::SystemConfig& AppliedSystemConfig() const {
        return m_appliedSystemConfig;
    }
    // Computed on demand from effective simulation gates, tuning and resolved calendar.
    [[nodiscard]] std::string SystemConfigIdentity() const;
    // Explicit historical inspection only; never a fallback for live admission.
    [[nodiscard]] std::string LegacyRevision3SystemConfigIdentity() const;
    // Pre-world admission can supply the calendar selected for the intended world.
    [[nodiscard]] std::string SystemConfigIdentity(const WorldCalendar& calendar) const;
    // Resolved preset and dependencies plus the captured distant content binding.
    // Shared by TCP Hello, lockstep and replay; never re-reads content.
    [[nodiscard]] const std::string& PresetContentHash() const {
        return m_presetContentHash;
    }
    // Const snapshot of the effective values used by identity and replay admission.
    [[nodiscard]] luminumbra::core::SimulationIdentityValues EffectiveIdentityValues() const;
    [[nodiscard]] std::map<std::string, bool> EffectiveSimulationGates() const;

    void SetEcologyTuning(const luminumbra::ai::EcologyTuning& t) {
        m_ecologyTuning = t;
    }
    [[nodiscard]] const luminumbra::ai::EcologyTuning& GetEcologyTuning() const {
        return m_ecologyTuning;
    }
    // Full-control: per-system creature tuning. All default to compiled constants -> byte-identical
    // until the client/server overrides them from SystemConfig (ai::Resolve* in SimTuningConfig.h).
    void SetWildlifeFoliageTuning(const luminumbra::ai::WildlifeFoliageTuning& t) {
        m_wildlifeFoliageTuning = t;
    }
    void SetThirstTuning(const luminumbra::ai::ThirstTuning& t) {
        m_thirstTuning = t;
    }
    void SetScavengingTuning(const luminumbra::ai::ScavengingTuning& t) {
        m_scavengingTuning = t;
    }
    void SetForagingTuning(const luminumbra::ai::ForagingParams& t) {
        m_foragingTuning = t;
    }
    // Capacity/lifespan use fixed session rules until a versioned config identity admits
    // overrides. Low-level tick callers can still use fast synthetic lifecycle tuning.
    void SetReproductionTuning(const luminumbra::ai::ReproductionTuning& t);
    [[nodiscard]] const luminumbra::ai::ReproductionTuning& GetReproductionTuning() const {
        return m_reproductionTuning;
    }
    void SetCircadianAmplitude(float a) {
        m_circadianAmplitude = a;
    }
    void SetPlantMutationRate(float rate) {
        m_plantMutationRate = rate < 0.0f ? 0.0f : rate;
    }
    // Weather-driven rain is enabled by default (sim.hydrology_weather).
    // Stored pre-world; wired into the water solver at CreateWorld/LoadWorld once the
    // weather + water systems exist. Explicit OFF = null wiring = byte-identical.
    // scale_mm: full precipitation (1.0) adds this many mm/tick to a cell.
    void SetWeatherRainEnabled(bool enabled, std::int32_t scale_mm = 25) {
        m_weatherRainEnabled = enabled;
        m_weatherRainScaleMm = scale_mm;
    }
    // Stored pre-world; ordinary Create/Load conserves finite water.
    void SetFiniteHydrologyEnabled(bool enabled) {
        m_finiteHydrologyEnabled = enabled;
    }
    [[nodiscard]] bool FiniteHydrologyEnabled() const {
        return m_finiteHydrologyEnabled;
    }
    [[nodiscard]] bool WeatherRainEnabled() const {
        return m_weatherRainEnabled;
    }
    [[nodiscard]] bool WeatherEventsEnabled() const {
        return m_weatherEventsEnabled;
    }
    // High-resolution water is enabled by default (sim.water_high_res).
    // Stored pre-world; applied once at CreateWorld/LoadWorld before the first update.
    // The chosen resolution affects water/world hashes and must match on every peer.
    // Explicit OFF = Medium (8x8, 2 m cells); ON = High (16x16, 1 m cells), whose
    // 4096-cell budget derives a 16-chunk sim window. Loading a current-format save
    // resizes its water grids in one boot-time pass if needed (LoadWorldStateFrom).
    void SetWaterHighResEnabled(bool enabled) {
        m_waterHighResEnabled = enabled;
    }
    // Exposes the deterministic weather-event schedule (Markov epoch windows) on the
    // session behind sim.weather_events (explicit OFF -> always Clear/0: byte-identical).
    // Pure read: same (tick, world seed + 25) -> same state; a consumer must ALSO be a
    // participant (the scent/plant opt-in discipline) before its behavior may change.
    void SetWeatherEventsEnabled(bool enabled) {
        m_weatherEventsEnabled = enabled;
    }
    [[nodiscard]] luminumbra::sim::WeatherEventState CurrentWeatherEvent() const;

    // Enables the stateful energy-field layer (sim.aether_state,
    // explicit OFF). Stored pre-world; the layer is constructed at CreateWorld/
    // LoadWorld ONLY when enabled — OFF means no allocation, no tick work, zero
    // sub-hash bytes, saves unchanged (byte-identical by construction). The
    // layer is world-anchored sparse-page truth (the re-derivable
    // AetherFieldSystem above is the ambience half; this one holds
    // gameplay-caused deposits). Ticked in TickSimulation directly after the
    // re-derivable field, anchored on the SAME replicated stream anchor.
    void SetAetherStateEnabled(bool enabled) {
        m_aetherStateEnabled = enabled;
    }
    [[nodiscard]] bool AetherStateEnabled() const {
        return m_aetherStateEnabled;
    }
    luminumbra::fields::EnergyFieldState* GetEnergyFieldState() {
        return m_energyFieldState.get();
    }
    const luminumbra::fields::EnergyFieldState* GetEnergyFieldState() const {
        return m_energyFieldState.get();
    }
    Luminumbra::scripting::LuaState* GetScriptState() {
        return m_scriptState.get();
    }
    const Luminumbra::scripting::LuaState* GetScriptState() const {
        return m_scriptState.get();
    }
    // The aether_state:v1: additive sub-hash (StableChecksum over the layer's
    // canonical bytes), or EMPTY when the layer is off/absent/all-zero — the
    // scent/plant empty-neutral contract. The runner folds a nonempty value
    // into the |aether: world_hash slot (-3) and surfaces it as its own
    // named diagnostic for the heavy oracle's authoritative compare.
    [[nodiscard]] std::string ComputeAetherStateSubHash() const;

    // Pure regional projections shared by concrete systems and reference samplers.
    [[nodiscard]] bool CanSampleRegionalWindInParallel() const noexcept override;
    [[nodiscard]] bool CanSampleRegionalWeatherInParallel() const noexcept override;
    [[nodiscard]] Vec2 SampleRegionalWind(const Vec3& position,
                                          Systems::WindLayer layer) const final;
    [[nodiscard]] Systems::WeatherSample SampleRegionalWeather(const Vec3& position) const final;
    [[nodiscard]] float SampleRegionalAether(const Vec3& position) const override;
    // Fixed per-system diagnostics use the same canonical bytes as the bound samplers.
    [[nodiscard]] std::string ComputeRegionalWindSubHash() const override;
    [[nodiscard]] std::string ComputeRegionalWeatherSubHash() const override;
    [[nodiscard]] std::string ComputeRegionalAetherSubHash() const override;

    // Returns the per-world species-definition table, loaded at world
    // create/load from <root>/data/common/creatures/species/*.json (filename-sorted — a pure
    // function of file content, never filesystem iteration order). Each entry's behaviour
    // blocks (IAUS "brain" overrides + "genome_ranges") default to the compiled constants,
    // so a missing directory / absent overrides resolve byte-identically to the compiled-in
    // behaviour. The creature brain and reproduction systems resolve each entity's behaviour
    // weights and genome bounds through this table. Never null after CreateWorld/LoadWorld;
    // null before either (callers must null-check).
    [[nodiscard]] const luminumbra::ai::CreatureSpeciesRegistry* GetSpeciesTable() const {
        return m_speciesTable.get();
    }

    // Collision for the kit rocks that stand in the world. The source gets each new world
    // and returns its field, or null for none. Host and clients must install the same
    // source and kit before the world opens. A saved-world check may call it off the main
    // thread, for a world that nothing else uses.
    void SetRockFieldSource(RockFieldSource source) {
        m_rockFieldSource = std::move(source);
    }
    [[nodiscard]] const RockFieldSource& GetRockFieldSource() const {
        return m_rockFieldSource;
    }
    // The same for the trunks and boulders of the scenery (World::WorldSceneSolids). Grown
    // plants join them every tick.
    void SetSceneSolidSource(SceneSolidSource source) {
        m_sceneSolidSource = std::move(source);
    }
    [[nodiscard]] const SceneSolidSource& GetSceneSolidSource() const {
        return m_sceneSolidSource;
    }
    // Refuses to open a save with kit rocks while no source is set. For dedicated servers:
    // a client may still open its own world, without the rocks.
    void SetRockKitRequired(bool required) {
        m_rockKitRequired = required;
    }
    // RockField::shapes_digest of the open world, or 0 without kit rocks. Peers compare it
    // when they join.
    [[nodiscard]] std::uint64_t RockKitDigest() const;
    // A hash of the game data tables that every peer of one world must share, such as the race
    // bodies (RaceBodies::SessionDigest), or 0 without any. It is part of the runtime checkpoint
    // configuration, so that peers with other tables refuse each other with a reason.
    void SetGameTablesDigest(std::uint64_t digest) {
        m_gameTablesDigest = digest;
    }
    [[nodiscard]] std::uint64_t GameTablesDigest() const {
        return m_gameTablesDigest;
    }

    // Container definition and item tables. A save that carries container state refuses to load
    // without them, and a save validates its containers against them when set. Install before
    // opening a world; the tables are immutable once shared.
    void SetContainerTables(std::shared_ptr<const Containers::ContainerTables> tables) {
        m_containerTables = std::move(tables);
    }
    [[nodiscard]] const Containers::ContainerTables* GetContainerTables() const {
        return m_containerTables.get();
    }

    // Immutable admission, rates and limits for all regional creature consumers.
    [[nodiscard]] const luminumbra::ai::DistantPolicy* GetDistantPolicy() const {
        return m_distantPolicy.get();
    }

    // Set before creating/opening a world, like the other sim feature keys.
    void SetActiveRegionsEnabled(bool enabled) {
        m_simulationEventBus.set_durable(enabled);
        m_activeRegionsEnabled = enabled;
    }
    [[nodiscard]] bool ActiveRegionsEnabled() const {
        return m_activeRegionsEnabled;
    }
    [[nodiscard]] const WorldClock& GetWorldClock() const override {
        return m_worldClock;
    }
    [[nodiscard]] WorldCalendar GetRenderCalendar() const {
        return m_activeRegionsEnabled ? m_worldClock.calendar()
                                      : m_renderCalendar.value_or(WorldCalendar::Legacy());
    }
    [[nodiscard]] const ActiveRegionLedger& GetActiveRegionLedger() const {
        return m_activeRegionLedger;
    }
    [[nodiscard]] const RegionSchedule& GetRegionSchedule() const {
        return m_regionSchedule;
    }
    [[nodiscard]] const GroundObjectStore& GetGroundObjects() const {
        return m_groundObjects;
    }
    // A waiting drop is already counted against the departure limit. It can
    // move directly to a hand even when no more ground items can be taken.
    [[nodiscard]] const std::deque<GroundObject>& WaitingDrops() const;
    [[nodiscard]] std::size_t GroundPickupRoom() const;
    [[nodiscard]] const FieldPageState& GetFieldPages() const {
        return m_fieldPages;
    }
    // Diagnostics for the reused storage of scheduled page ticks.
    [[nodiscard]] const ScheduledFieldBuffers& GetScheduledFieldBuffers() const {
        return m_scheduledFieldBuffers;
    }
    // Authoritative simulated ground trace field (trample/paths, burn scorch, spills/blood).
    // Empty by default: worlds without traces write no member and add no hash bytes.
    [[nodiscard]] SimulatedTraceField& GetTraceField() {
        return m_traceField;
    }
    [[nodiscard]] const SimulatedTraceField& GetTraceField() const {
        return m_traceField;
    }
    // Land players have visited and the terrain generator revision that made it. Saved with the
    // world; adds nothing to world hashes.
    [[nodiscard]] const ExploredAreaRecord& GetExploredAreas() const {
        return m_exploredAreas;
    }
    // Structures that any player of this world has come near, oldest first. Saved with the
    // world; adds nothing to world hashes.
    [[nodiscard]] const DiscoveredPlaces& GetDiscoveredPlaces() const {
        return m_discoveredPlaces;
    }
    // The terrain generator revision that must make a column: the recorded one where players have
    // been, `current` elsewhere. Generation does not ask yet, because only one revision exists;
    // a change that adds a second must choose the generator here for every column.
    [[nodiscard]] std::uint32_t TerrainGeneratorFor(ChunkColumn column,
                                                    std::uint32_t current) const {
        return m_exploredAreas.generator_for(column, current);
    }
    // The local-player and anchor setters call this; hosts that use neither call it directly.
    void RecordExploredAreas(std::span<const Vec3> players);
    // Before a world is created or loaded: how many regions of baked relief it keeps, for
    // example SHIELD_WorldSystem::kClientHydroCacheRegions. 0 keeps the server size.
    void SetGroundCacheRegions(std::size_t regions) {
        m_groundCacheRegions = regions;
    }
    // On: the footprints of players and animals, fires and kills of this world are part of its
    // state. Every copy of a shared world has to use the same setting.
    void SetSimulatedTracesEnabled(bool enabled) {
        m_simulatedTracesEnabled = enabled;
    }
    [[nodiscard]] bool SimulatedTracesEnabled() const {
        return m_simulatedTracesEnabled;
    }
    // Convenience server-side trace recording bound to the session simulation tick.
    bool RecordTraceStep(Vec3 at, Vec3 travel_dir, TraceActorKind actor = TraceActorKind::Player);
    bool RecordTraceBurn(Vec3 at, std::uint64_t duration_ticks = 0);
    bool RecordTraceSpill(Vec3 at,
                          Vec3 travel_dir = Vec3{0.0f},
                          TraceActorKind actor = TraceActorKind::Blood);
    // Observes active registry fire/creature events and supplied mover positions into m_traceField.
    void ObserveSimulatedTraces(std::span<const std::pair<std::uint64_t, Vec3>> movers = {});
    // Const diagnostic of the persisted ambient sampling position.
    [[nodiscard]] const Vec3& GetAmbientFieldAnchor() const {
        return m_ambientFieldAnchor;
    }
    // Session-lifetime dispatch traces, excluded from identity and saves. The ecology
    // projection retains the original pollination and disease diagnostic.
    [[nodiscard]] std::uint64_t GetSimulationScheduleTraceHash() const;
    [[nodiscard]] std::uint64_t GetEcologyScheduleTraceHash() const;
    // Order of the collect, ripen, germinate and remove passes inside the crop stage.
    [[nodiscard]] std::uint64_t GetCropScheduleTraceHash() const;
    // Observational foliage preparation/publication counts; excluded from identity and saves.
    [[nodiscard]] std::uint64_t GetFoliageSelectionVisits() const;
    [[nodiscard]] std::uint64_t GetFoliageRegistryStageVisits() const;
    [[nodiscard]] std::uint64_t GetFoliageRegistryPublications() const;
    // Plant-owner visits while preparing persistence deadlines, including rejected owners.
    [[nodiscard]] std::uint64_t GetFoliagePersistenceOwnerVisits() const;
    // Runtime-only diagnostics; neither encoded nor hashed.
    [[nodiscard]] std::size_t GetFoliageHistorySize() const;
    [[nodiscard]] std::uint32_t GetFoliageReplayRemainingSteps() const;
    [[nodiscard]] std::uint64_t GetFoliageReplayCellVisits() const;
    [[nodiscard]] std::uint64_t GetFoliageReplayPreparationPages() const;
    struct FoliageIndexWork {
        std::uint64_t members = 0, windows = 0, captured_pages = 0, flattened_pages = 0;
        std::uint64_t border_scans = 0;
        bool operator==(const FoliageIndexWork&) const = default;
    };
    [[nodiscard]] FoliageIndexWork GetFoliageIndexWork() const;
    [[nodiscard]] bool SameFoliageIndexes(const GameSession& other,
                                          std::string* mismatch = nullptr) const;
    // Defined only in the test seam, like the partial authority profile constructor.
    void RebuildFoliageEachTickForTesting();
    // Lifetime terrain height/material query pairs; derived cache work, never hashed or saved.
    [[nodiscard]] std::uint64_t GetPlantTerrainQueryMisses() const;
    // Read-only diagnostics of the live legacy foliage grids.
    [[nodiscard]] const luminumbra::foliage::SoilGrid* GetFoliageSoilGrid() const;
    [[nodiscard]] const luminumbra::foliage::IrrigationGrid* GetFoliageIrrigationGrid() const;
    // Water in the ground at a place, 0..1000, with or without active regions.
    [[nodiscard]] std::int32_t GetFoliageMoisture(const Vec3& position) const;

    // Observational candidate size during a tick; never persisted or hashed.
    [[nodiscard]] std::size_t GetRegionalFieldCandidatePageCount() const {
        return m_regionalFieldView ? m_regionalFieldView->page_count() : 0;
    }
    // Due owners inspected for activation this tick; never persisted or hashed.
    [[nodiscard]] std::size_t GetRegionalFieldActivationVisits() const {
        return m_regionalFieldActivationVisits;
    }
    // Records copied from live owners during staging; never persisted or hashed.
    [[nodiscard]] std::size_t GetRegionalWeatherCandidateRecordCount() const {
        return m_regionalFieldView ? m_regionalFieldView->staged_weather_records() : 0;
    }
    // Observational storm conversions this tick; never persisted or hashed.
    [[nodiscard]] std::size_t GetRegionalWeatherProjectionCount() const {
        return m_regionalWeatherProjectionCount;
    }
    [[nodiscard]] std::size_t GetRegionalWeatherScanCount() const {
        return m_regionalWeatherScanCount;
    }
    [[nodiscard]] std::size_t GetRegionalWeatherScheduleVisits() const {
        return m_regionalWeatherScheduleVisits;
    }
    [[nodiscard]] std::size_t GetRegionalWeatherProjectionVisitCount() const {
        return m_regionalWeatherProjectionVisitCount;
    }
    // Observational nonempty advancement passes; never persisted or hashed.
    [[nodiscard]] std::uint64_t GetGroundObjectAdvanceCount() const {
        return m_groundObjectAdvanceCount;
    }
    [[nodiscard]] GroundNotifications CaptureGroundNotifications() const;
    // A fatal scheduler/obligation fault. Once latched the session is fail-stop: the
    // simulation clock is rewound to the faulting tick, no further ticks run, and hosts
    // are expected to stop. Saving requires a consistent collision publication.
    struct RegionSchedulerFault {
        std::uint64_t tick = 0;
        std::string message;
    };
    // Observational counters of rejected host inputs; never hashed, digested or saved.
    struct RegionInputRejections {
        std::uint32_t anchors = 0, edits = 0, pins = 0;
        std::uint32_t ground_spawns = 0;
    };
    [[nodiscard]] const std::optional<RegionSchedulerFault>& GetRegionSchedulerFault() const {
        return m_regionFault;
    }
    [[nodiscard]] const RegionInputRejections& GetRegionInputRejections() const {
        return m_regionInputRejections;
    }
    // Set before world creation. An absent ledger preserves these settings; a persisted
    // ledger must match an explicit override or loading refuses. Without an override,
    // loaded settings become the effective configuration, also retained by world resets.
    void SetRegionSchedulerConfig(RegionSchedulerConfig config);
    // Enabled host profiles stage walking input for preflight and publish it on a counted tick.
    // Noclip and invalid inputs preserve the last valid input and committed anchor.
    void SetLocalPlayerSimulationPosition(const Vec3& feet, bool walking);
    void SetReplicatedSimulationAnchors(std::vector<Vec3> anchors);
    // Production uses the same active-region gate for host physics and fixed-tick water.
    [[nodiscard]] bool SimulationHostIntegrationEnabled() const {
        return m_activeRegionsEnabled && m_authorityProfile.simulation_host_integration;
    }
    // Bounded host input publication. Refusal leaves the previous inputs intact.
    bool SetHostSimulationAnchors(std::span<const Vec3> anchors);
    // Hosts can share the entry scan across adjacent admission calls. Within this scope
    // writers must borrow GetRegistry() anew or signal their edits through EnTT. Outside
    // it, even an old reference can be used between any two calls.
    class PlantCollisionScope {
    public:
        explicit PlantCollisionScope(GameSession& session)
            : m_session(session) {
            ++m_session.m_plantScopeDepth;
        }
        ~PlantCollisionScope() {
            if (--m_session.m_plantScopeDepth == 0)
                m_session.m_plantScanShared = false;
        }
        PlantCollisionScope(const PlantCollisionScope&) = delete;
        PlantCollisionScope& operator=(const PlantCollisionScope&) = delete;

    private:
        GameSession& m_session;
    };
    // Publish between-tick edits before the first roster, spawn or physics read.
    [[nodiscard]] bool PreparePlantCollisions();
    // Called before host physics and again before session consumers. A fixed-tick host's
    // uncounted frame (max tick) reads the last publication. Never accepts render anchors.
    bool PrepareSimulationCollisions(std::uint64_t tick);
    // Body collision and field views. Reserving builds one bounded
    // collision view from the requested owners plus the host anchors that no
    // owner already covers (appended last, in host order, with tokens carrying
    // kHostAnchorTokenBit). It never touches the simulation clock, the RNG or any
    // hash, and works in regional and nonregional hosts alike: the legacy
    // PrepareSimulationCollisions success, which is a no-op when active regions or
    // durable residency are off, supplies no view. A refusal is global, invalidates
    // the previous view and spends nothing; an owner without local coverage waits.
    [[nodiscard]] body::PrepareOutcome
    ReserveBodyView(std::uint64_t tick,
                    std::span<const body::OwnerRequest> owners,
                    std::span<const body::OwnerGroupSpan> groups = {});
    // The read-point freeze, after the rigid step: freezes the explicit solids and
    // samples water and wind once per generation through `provider` (the session's
    // own grid-backed provider when null). A repeat call changes nothing.
    body::Refusal FreezeBodyView(const body::MediumProvider* provider = nullptr);
    // Null unless a reservation is live. The collision view additionally requires
    // the freeze for geometry queries; both go stale on any edit or newer tick.
    [[nodiscard]] const body::PreparedCollisionView* BodyCollisionView() const;
    [[nodiscard]] const body::MediumView* BodyMediumView() const;

    // ---- Body participation: one owner per tick ----------------------------
    // A participant is a body the shared step pipeline owns end to end: it is
    // frozen out of the legacy avatar and creature writers, its ECS transform and
    // animation pose are written once per settled tick from the published record,
    // and its collision view is reserved with the host's other work. With an
    // empty roster every path below is skipped, so hashes and replays are the
    // ones the legacy hosts produce. Bodies and legacy avatars may be mixed.
    struct BodyParticipant {
        body::BodyKey key;
        entt::entity entity = entt::null;       // the ECS entity the step mirrors, if any
        std::uint32_t slot = body::kNoHostSlot; // the legacy avatar slot it replaces
        body::BodyLoad load{};
        std::shared_ptr<const luminumbra::game::BipedPolicy> biped =
            nullptr; // null: default motion
        // Applied by the composed modules on top of `load`. Never saved.
        body::BodyCondition condition{};
        // Frozen for the body step. Consumers may outlive the collision lease.
        std::optional<float> water_level = std::nullopt;
    };
    // Counters for the one-writer rules; they never feed a hash or a save.
    struct BodyHostTrace {
        std::uint64_t dispatches = 0;
        std::uint64_t published_steps = 0;
        std::uint64_t refused_steps = 0;
        std::uint64_t isolated_bodies =
            0; // bodies a published step ended alone after their own fault
        std::uint64_t held_bodies = 0; // bodies a published step held in place (Held or Unproven)
        std::uint32_t max_held_ticks = 0; // the longest run of held ticks any body has had
        std::uint64_t step_restarts = 0;  // steps started over after a module fault
        std::uint64_t contact_passes = 0; // contacts passes rerun after dropping an attacker
        std::uint64_t refusal_logs = 0;   // distinct refusals written to the log
        std::uint64_t isolation_logs = 0; // distinct body isolations written to the log
        std::uint64_t idle_steps = 0;
        std::uint64_t view_unavailable = 0;
        std::uint64_t biped_waits = 0;             // bodies held for terrain or water reads
        std::uint64_t rigid_updates = 0;           // PhysicsSystem::update by this session
        std::uint64_t avatar_updates = 0;          // update_avatars by StepHostPhysics
        std::uint64_t creature_avatar_updates = 0; // update_avatars by the creature bridge
        std::uint64_t pose_samples = 0;            // body-owned pose writes
        std::uint64_t publication_hash = 0;        // rolling hash of the published records
    };
    struct BodyMotionSample {
        Vec3 position{};
        Vec3 velocity{};
    };
    // Adds a body at its ledger's state. The slot comes from the entry's host slot
    // or the entity's creature motor; it is frozen out of the legacy writers for
    // as long as the body participates. Refused (nothing changes) for a duplicate
    // key, a duplicate entity or slot, a dead entity or a slot without a character.
    bool AddBodyParticipant(body::BodyEntry entry,
                            entt::entity entity = entt::null,
                            body::BodyLoad load = {});
    bool RemoveBodyParticipant(const body::BodyKey& key);
    // Selects the composed biped modules for a registered body. Refused once a
    // body has a policy, so no key can ever gain a second motion writer.
    bool ComposeBiped(const body::BodyKey& key,
                      std::shared_ptr<const luminumbra::game::BipedPolicy> policy);
    // Holds until the next call. A module sets it before bodies.step in every tick, from
    // state that it saves itself. False if the body does not participate.
    bool SetBodyCondition(const body::BodyKey& key, const body::BodyCondition& condition);
    // Metres of water above a body's feet, from the water sampled for the tick's body step.
    // Zero on dry ground and without a sample.
    [[nodiscard]] float BodyWaterDepth(const body::BodyKey& key) const;
    // Presentation and input callbacks of a local host, run on the tick thread
    // around each roster step. `before` may admit the tick's intent. `after`
    // reads the settled states and may gather cover from the tick's own view.
    // Neither may add or remove bodies.
    struct BodyTickHooks {
        std::function<void(std::uint64_t)> before;
        std::function<void(std::uint64_t)> after;
        bool reads_plants_only = false; // Both callbacks leave all plant components alone.
    };
    void SetBodyTickHooks(BodyTickHooks hooks);
    // Collision near `box` for a caller outside the roster step. The live tick
    // view answers first; with `anchor` set an uncovered box reserves its own
    // view there. The next tick reserves again. False leaves `out` faulted.
    bool GatherBodyScene(const body::PathBox& box,
                         body::CandidateSet& out,
                         body::WorkBudget& budget,
                         const std::optional<Vec3>& anchor = std::nullopt);
    // Builds one idle body for the standing eye `anchor`, checked against the
    // collision around it. A place that overlaps the ground slightly, as an old
    // anchor or an edited world can, is lifted to the first clear height.
    bool AdmitBodySpawn(body::ContinuationPlan plan,
                        Vec3 anchor,
                        body::RestoredBodies& out,
                        std::string& error);
    // Whether a new body could stand at `anchor` now, free of the ground and of every other
    // body. After the shared plant publication, probing creates no collision or body.
    bool ProbeBodySpawn(const Vec3& anchor, std::string& error);
    // Adds, removes and resets bodies of a headless plan between two ticks, and replaces the
    // plan's avatar order. Everything changes or nothing does. The outcome depends only on the
    // world and on `change`, so all hosts of a joined session agree. The caller renews its
    // avatars and ConfigureOwnerContinuation afterwards.
    bool ChangeBodyOwners(const body::BodyOwnerChange& change,
                          const std::shared_ptr<const luminumbra::game::BipedPolicy>& policy,
                          std::map<std::uint64_t, GroundObject>& released,
                          std::string& error);
    // Names the bodies of a captured owner state in the plan of this session, before that state
    // is adopted. For a headless plan. False leaves the plan as it is.
    bool BindSavedBodies(const std::string& owner_continuation, std::string& error);
    // The current plan. ChangeBodyOwners and BindSavedBodies replace it.
    [[nodiscard]] const std::shared_ptr<const body::ContinuationPlan>& BodyPlan() const {
        return m_continuationOptions.body_plan;
    }
    [[nodiscard]] body::CommandLinks BodyCommandLinks() const {
        return {BodyPlan().get(), m_bodyRoster, m_bodyCustody, m_groundObjects};
    }
    // The states of a composed body after each of `commands`, as if it were alone and the world
    // stood still. The first command is for the tick after the body's own, whatever tick it
    // names. Changes no simulation state. Shorter than `commands`, or empty, where the ground
    // ahead is not readable or a command is not valid.
    [[nodiscard]] std::vector<body::BodyState>
    ForecastBody(const body::BodyKey& key, std::span<const body::BodyIntentV1> commands);
    // Checks bodies from an exact save against the restored world. Call it once
    // before the first tick when the plan says `host_checks_scene`. It changes no
    // simulation state. False names the reason, and the caller must not step.
    bool CheckRestoredBodies(std::string& error);
    // Queues a rigid-update impulse produced during `produced_tick`; it applies at
    // the next step, once.
    bool QueueBodyImpulse(const body::BodyKey& key,
                          const std::array<std::int32_t, 3>& delta_mm_s,
                          std::uint64_t produced_tick);
    [[nodiscard]] std::string BodyContinuationIdentity() const;
    [[nodiscard]] std::vector<body::HeldContinuation>& BodyCustody() {
        return m_bodyCustody;
    }
    [[nodiscard]] const std::vector<body::HeldContinuation>& BodyCustody() const {
        return m_bodyCustody;
    }
    // What hands and strikes did in the newest body step. Empty after a tick without one.
    [[nodiscard]] const luminumbra::game::CombatReport& BodyCombat() const {
        return m_bodyCombat;
    }
    // The last ticks in which hands or strikes did something, oldest first. Several of them can
    // fall into one frame. Presentation only: it is neither saved nor sent.
    struct CombatEvents {
        std::uint64_t serial = 0; // counts up from 1 within this session
        std::uint64_t tick = 0;
        luminumbra::game::CombatReport report;
    };
    [[nodiscard]] const std::vector<CombatEvents>& CombatLog() const {
        return m_combatLog;
    }
    // Takes the item out of the hand in this tick's body step and then calls `then` with
    // it. Call it during a tick, before the bodies step. False when the hand is empty or
    // already gives its item away. The request ends with the tick: a body that cannot
    // step keeps its item.
    using SpentItem = std::function<void(const GroundObject&)>;
    bool SpendHeldItem(const body::BodyKey& owner, SpentItem then);
    // A destination that can refuse. Only a successful transfer empties the hand.
    using ItemDestination = std::function<bool(const GroundObject&)>;
    bool TransferHeldItem(const body::BodyKey& owner, ItemDestination accept);
    // True while the body is dead or waiting for its absent player.
    [[nodiscard]] bool BodyIsDown(const body::BodyKey& key) const;
    // Eats the item in the hand: it leaves the world and its food counts in this tick's body
    // step. Call it as SpendHeldItem. Every refusal leaves the item where it is.
    [[nodiscard]] SessionActionResult EatHeldItem(const body::BodyKey& owner,
                                                  std::optional<std::uint64_t> tick = std::nullopt);
    // The caller takes the item away on Done. Decide freshness at the time of the request.
    [[nodiscard]] SessionActionResult EatItem(const body::BodyKey& owner,
                                              std::uint32_t type,
                                              Containers::ItemState state,
                                              std::optional<std::uint64_t> tick = std::nullopt);
    [[nodiscard]] SessionActionResult
    MayEat(const body::BodyKey& owner,
           std::uint32_t type,
           Containers::ItemState state,
           std::optional<std::uint64_t> tick = std::nullopt) const;
    // Puts an item that lies on the ground into a free hand in this tick's body step,
    // from any distance. The same rules as for SpendHeldItem. The item keeps lying
    // where it is when the hand cannot take it.
    bool GiveGroundItem(const body::BodyKey& owner, std::uint64_t object);
    // A creature's strike reaches an avatar in this tick's body step. Call it before that
    // step. False for a strike without force, for a body that has no arms, is down or is not
    // here, and for the second strike of the same creature on it in one tick. The published
    // impact then hurts it like any other one.
    bool StrikeAvatar(const luminumbra::game::CreatureStrike& strike);
    [[nodiscard]] const GroundObject* HeldItemOf(const body::BodyKey& owner) const;
    // True while this hand has a spend, a gift, a meal or a deposit reservation that the next body
    // step decides. A guarded change of what the hand holds must wait for it.
    [[nodiscard]] bool HandRequestPending(const body::BodyKey& owner) const;
    // The state, and only the state, of the one item that the hand of `owner` holds, when it is
    // the object `object`. Null for any other hand, object or a second grip. For the guarded
    // cell operations: the caller has checked the whole change first, edits in place without
    // allocating, and nothing observes the hand in between. Valid until the custody changes.
    [[nodiscard]] Containers::ItemState* HeldItemStateForEdit(const body::BodyKey& owner,
                                                              std::uint64_t object);
    // Whether the actions of a shared session decide for the players of this world. Then no
    // solo command may change what they carry.
    [[nodiscard]] bool HasSessionPlayers() const {
        return m_sessionPlayers != nullptr;
    }
    // Gives a new body the item its player held in the save. Call it before the body
    // joins. False leaves the state unchanged.
    bool RestoreHeldItem(const luminumbra::game::BipedPolicy& policy, body::BodyState& state);
    [[nodiscard]] body::BodyRegistry& BodyRoster() {
        return m_bodyRoster;
    }
    [[nodiscard]] const body::BodyRegistry& BodyRoster() const {
        return m_bodyRoster;
    }
    [[nodiscard]] std::span<const BodyParticipant> BodyParticipants() const {
        return m_bodyParticipants;
    }
    [[nodiscard]] bool BodyParticipationActive() const {
        return !m_bodyRoster.empty();
    }
    [[nodiscard]] const body::BodyStepResult& LastBodyStep() const {
        return m_lastBodyStep;
    }
    [[nodiscard]] const BodyHostTrace& BodyTrace() const {
        return m_bodyTrace;
    }
    // The settled position and velocity of a participant, in metres and m/s.
    [[nodiscard]] std::optional<BodyMotionSample>
    BodyParticipantMotion(const body::BodyKey& key) const;
    // Select once at host boot from fixed world-space seam candidates.
    // Pure preset samplers only; absence refuses a dry workload.
    [[nodiscard]] std::optional<Vec3> DefaultSimulationSmokeAnchor() const;
    // Const diagnostic: count wet cell pairs at the selected X region seam.
    [[nodiscard]] int SimulationSmokeWetRegionSeamPairs(const Vec3& anchor) const;
    // Opt a creature into durable simulation. Physics intent requires locomotion state.
    bool AdmitCreature(entt::entity entity);
    // Work counters of the last tick, for tests and gates that bound wildlife cost:
    // player-distance tests, promotion places searched, living-animal census visits, and
    // movement probes (a move that reached a limit check).
    [[nodiscard]] std::size_t WildlifeDistanceChecks() const {
        return m_wildlifeDistanceChecks;
    }
    [[nodiscard]] std::size_t WildlifePromotionPlaces() const {
        return m_wildlifePromotionPlaces;
    }
    [[nodiscard]] std::size_t WildlifeCensusVisits() const {
        return m_wildlifeCensusVisits;
    }
    [[nodiscard]] std::size_t WildlifeMovementProbes() const {
        return m_wildlifeMovementProbes;
    }
    void NotifyGroundObjectEdit(const Vec3& position);
    void PinActiveRegion(RegionKey key, bool pinned);
    void RecordActiveRegionWork(RegionWork work);
    // Main-thread only, like the other host inputs. Returns the new persistent id, or 0 when the
    // flag is off (no state touched) or the spawn is refused.
    std::uint64_t SpawnGroundObject(std::uint32_t type,
                                    std::int64_t x_mm,
                                    std::int64_t y_mm,
                                    std::int64_t z_mm,
                                    std::uint64_t despawn_after,
                                    std::uint32_t payload,
                                    std::optional<Containers::ItemState> state = std::nullopt);
    std::uint64_t SpawnGroundObject(std::uint32_t type,
                                    Vec3 position,
                                    std::uint32_t despawn_after,
                                    std::uint32_t payload);
    // For a thing that a place put there on purpose. It never ages out, and it lies exactly at
    // the given height (for example on a bench top) instead of settling onto the terrain below
    // it. The height is saved and sent to joining players like any other. Same refusals and
    // return value as SpawnGroundObject.
    std::uint64_t SpawnPlacedGroundObject(std::uint32_t type,
                                          std::int64_t x_mm,
                                          std::int64_t y_mm,
                                          std::int64_t z_mm,
                                          std::uint32_t payload);
    // Digs or fills a sphere of ground and lets the objects on it settle again. False when
    // the ground is not available or stays as it was.
    bool EditTerrain(const Vec3& centre, float radius, bool fill);
    // Takes an object out of the world, for example into a player's hands. The caller keeps
    // the record. Empty when there is no such object.
    [[nodiscard]] std::optional<GroundObject> TakeGroundObject(std::uint64_t id);
    // Puts a taken object back at its new position under its own id. It may lie down where a
    // new one of its type could not be placed. An object that never ages (a placed one) gets
    // the catalogue's despawn_after and a fresh age here and in RestGroundObject, so once it
    // has been in a hand it ages out like any dropped item.
    bool ReturnGroundObject(GroundObject object);
    // Whether something let go of here could come to rest and stay.
    [[nodiscard]] bool GroundTakesObjects(const std::array<std::int64_t, 3>& at_mm) const;
    // Stands a body up at rest at the first of these places that is free, has ground under it, is
    // not in deep water and whose final position `fits`. False when none is.
    bool ReturnBody(const body::BodyKey& key,
                    std::span<const std::array<std::int32_t, 3>> feet_mm,
                    const std::function<bool(const std::array<std::int64_t, 3>&)>& fits = {});
    // The terrain that something let go of here comes to rest on. None without any below.
    [[nodiscard]] std::optional<std::int64_t>
    GroundBelowMm(const std::array<std::int64_t, 3>& position_mm);
    // As above, but the object rests where it is, for example on a rock, until the ground
    // near it changes.
    bool RestGroundObject(GroundObject object);
    // Cheap definitive check whether the ground store could accept any returned object right now.
    [[nodiscard]] bool GroundAcceptsAnyObject() const;
    // Cheap check whether the ground store and region ledger can accept this returned object now.
    [[nodiscard]] bool GroundAcceptsObject(GroundObject object) const;
    // Diagnostic count of ground-object terrain surface samples taken in this session.
    [[nodiscard]] std::uint64_t GroundTerrainSampleCount() const {
        return m_groundTerrainSamples;
    }
    // Where a small ball that moves by `delta_mm` ends or first touches something that does
    // not move by itself. Call it between ticks. Bodies do not stop it. Empty when the scene
    // there is not readable. Changes no simulation state.
    struct BallSweep {
        std::array<std::int64_t, 3> position_mm{};
        bool touched = false;
        bool terrain = false;    // the ground, not a rock or another solid
        std::int32_t up_q15 = 0; // of the touched face, 32767 for level ground
    };
    [[nodiscard]] std::optional<BallSweep> SweepBall(const std::array<std::int64_t, 3>& from_mm,
                                                     const std::array<std::int32_t, 3>& delta_mm,
                                                     std::int64_t radius_mm);

    // One tick of a thrown item, from where it is to `to_mm`, against the animals in its way.
    // The first one it meets is hurt and runs from the thrower, `to_mm` becomes the place where
    // they met, and the answer is true.
    [[nodiscard]] bool ThrowAtCreatures(const ThrownItem& thrown,
                                        std::array<std::int64_t, 3>& to_mm,
                                        std::int64_t radius_mm,
                                        std::uint64_t tick);

    // Fold only when enabled, inside the existing ecology hash slot.
    [[nodiscard]] std::string FoldClockIntoEcologyHash(const std::string& ecology_hash) const;
    // Enabled chunk slot hashes authoritative truth across residency/save history. The default
    // path retains the existing streamed-state projection and wire/checkpoint slots.
    [[nodiscard]] std::string ComputeChunkStateHash();
    // Owner-thread checked observation. Failure publishes no legacy output slots.
    // The one-argument form captures every slot.
    [[nodiscard]] Persistence::AuthorityCaptureResult
    CaptureAuthorityHashes(const std::string& entity_snapshot_json = {});
    [[nodiscard]] Persistence::AuthorityCaptureResult
    CaptureAuthorityHashes(const std::string& entity_snapshot_json,
                           Persistence::AuthorityCaptureParts parts);
    [[nodiscard]] Persistence::AuthorityCaptureResult
    CaptureAuthorityHashes(const std::string& entity_snapshot_json,
                           Persistence::AuthorityCaptureParts parts,
                           Persistence::AuthoritySubHashMask requested,
                           Persistence::AuthorityHashWork* work = nullptr);
    // The multiplayer session check: a binary digest over the same authority state as the
    // Composite capture (every chunk or region, runtime slots and contributors), built without
    // formatting any text. Host and guests compare it every few ticks; it is not a save, replay
    // or checkpoint hash and never equals one. Empty where CaptureAuthorityHashes would refuse.
    [[nodiscard]] std::optional<std::uint64_t>
    CaptureSessionDigest(Persistence::AuthorityHashWork* work = nullptr);
    [[nodiscard]] bool IsSimulationTickBoundary() const {
        return !m_activeRegionsEnabled || (!m_simulationBatchInProgress && m_regionWork.empty());
    }

    // --- Fixed-rate simulation ---
    // Advances the 30 Hz simulation clock by one variable-dt frame and runs
    // the produced fixed ticks (clamped to the clock's catch-up limit). Per
    // fixed tick executes the deterministic system order, then the ordered event
    // bus drains every event published for that tick. Returns the number of
    // fixed ticks executed this frame. A host that updates water afterwards defers authority
    // promotion and calls sync_water_authority() once after its final water/streaming update.
    std::uint32_t TickSimulation(double frame_dt,
                                 bool defer_water_authority = false,
                                 SimulationTickTiming* timing = nullptr);

    // --- Module tasks and authoritative commands ---
    // Host thread, outside a tick. One owner registers its tasks and commands together;
    // any refusal leaves the session unchanged. Registration lasts for the session, across
    // world changes. A session without modules keeps its exact schedule and state.
    [[nodiscard]] SessionModuleResult RegisterModule(std::string_view owner,
                                                     SessionModule module) override;
    // Fires, thrown items, and the warmth, wetness and food of players. Every played world has
    // them. Register once, before a world exists; the session owns their state.
    [[nodiscard]] bool RegisterPlayModules(std::string& error);
    // Whether PackageIdentities names one of these modules, and not a script package.
    [[nodiscard]] static bool IsPlayContent(std::string_view package);
    // With the loose props of the installed kits. Without kinds a world has none.
    [[nodiscard]] bool RegisterPlayModules(std::string& error,
                                           std::shared_ptr<const World::PropCatalog> prop_kinds);
    // What the things of this world weigh, sound like and are good for. Set it before a world
    // opens, the same in every world of a session. Without it nothing gives items.
    void SetItems(std::shared_ptr<const luminumbra::game::ItemCatalogue> items);
    [[nodiscard]] const luminumbra::game::ItemCatalogue* Items() const {
        return m_items.get();
    }
    // The local player's seeds travel with the world save. Visiting players keep
    // seeds in SessionActions.
    [[nodiscard]] luminumbra::foliage::FarmingController& GetFarmingController();
    [[nodiscard]] std::uint64_t DropFarmingSeed(Vec3 feet, Vec3 forward);
    // The container traits of the items of this world. Null without items.
    [[nodiscard]] const Luminumbra::Containers::ItemTraitsTable* ItemContainerTraits() const;
    // The container traits of the item catalogue installed under root. Empty without a catalogue
    // (then error stays empty) or when it is refused (then error says why).
    [[nodiscard]] static std::optional<Luminumbra::Containers::ItemTraitsTable>
    InstalledItemContainerTraits(const std::filesystem::path& root, std::string& error);
    [[nodiscard]] static bool ValidItemAt(const GroundObject& object,
                                          const luminumbra::game::ItemCatalogue* items,
                                          std::uint64_t tick);
    // The fires of this world, by ascending id. Empty without the play modules.
    [[nodiscard]] std::span<const Hearth> PlacedHearths() const;
    [[nodiscard]] std::span<const Resident> PlacedResidents() const;
    // The same fires, to light, feed and cook on. Null without the play modules.
    [[nodiscard]] Hearths* Fires() const;
    // What players have thrown and still flies. Null without the play modules.
    [[nodiscard]] ThrownItems* Thrown() const;
    // The loose props of the world. Null without the play modules.
    [[nodiscard]] LooseProps* Props() const;
    // Warmth, wetness and food of everybody, and the rule of this world for them.
    [[nodiscard]] const BodyNeedsModule* Needs() const;
    // The health of everybody, and what a death costs. Null without the play modules.
    [[nodiscard]] BodyHealthModule* Health() const;
    // The hunting animals that attack players. Null without the play modules.
    [[nodiscard]] HunterAttacks* Hunters() const;
    // What the players carry beside the hand. Null without the play modules.
    [[nodiscard]] BodyPacks* Packs() const;
    // The containers that stand in the world. Null without the play modules.
    [[nodiscard]] WorldContainers* PlacedContainers() const;
    // Between ticks: places a burning hearth. Its logs fill the bed first and the rest stay
    // beside it. A refusal gives the reason and changes nothing.
    [[nodiscard]] bool PlaceLitHearth(const glm::vec3& position,
                                      std::uint32_t sky_open_milli,
                                      std::size_t logs,
                                      std::string& error);
    // Between ticks: loads hearth_sites.json under `data_root` and lays the initial riverside
    // hearths around the world's spawn point. Returns the number placed, or std::nullopt when
    // the rules cannot be loaded (`error` explains why).
    [[nodiscard]] std::optional<std::size_t>
    LayRiversideHearths(const std::filesystem::path& data_root, std::string& error);
    // Removes every callback of the owner. A refusal means the module must stay loaded.
    // Its queued commands finish as Unavailable. An unknown owner succeeds.
    [[nodiscard]] SessionModuleResult UnregisterModule(std::string_view owner) override;
    // Every module with a content digest, in registration order. Session hellos and join
    // requests carry the list, and refuse a peer that has another one.
    [[nodiscard]] std::vector<luminumbra::mods::PackageIdentity> PackageIdentities() const;
    // Every module's components, for replication. Valid until the next module change.
    [[nodiscard]] const ComponentRegistry& RegisteredComponents() const override;
    // Validates now and executes at the start of the next fixed tick, before regional
    // activation. The host supplies the grant. A session that mirrors another
    // authority must not accept commands here.
    Commands::Result SubmitCommand(std::string_view line, Commands::Context context);
    [[nodiscard]] const Commands::Registry& GetSimulationCommands() const noexcept {
        return m_simulationCommands;
    }
    // Final results in execution order, including commands cancelled by an unload, a
    // world change or a fault. Keeps the newest 256 until the host takes them.
    [[nodiscard]] std::vector<Commands::HistoryEntry> TakeCommandResults();

    // Opt-in observation; never part of persistent or hashed session state.
    void SetSimBudgetTelemetryEnabled(bool enabled) {
        m_simBudgetTelemetry.SetEnabled(enabled);
    }
    [[nodiscard]] luminumbra::simulation::SimBudgetTelemetry& GetSimBudgetTelemetry() {
        return m_simBudgetTelemetry;
    }
    [[nodiscard]] const luminumbra::simulation::SimBudgetTelemetry& GetSimBudgetTelemetry() const {
        return m_simBudgetTelemetry;
    }

    [[nodiscard]] std::uint64_t GetSimulationTickCount() const noexcept {
        return m_activeRegionsEnabled ? m_worldClock.tick() : m_simulationClock.tick_count();
    }
    [[nodiscard]] const luminumbra::core::SimulationClock& GetSimulationClock() const noexcept {
        return m_simulationClock;
    }
    const luminumbra::simulation::OrderedEventBus& GetSimulationEventBus() const noexcept {
        return m_simulationEventBus;
    }
    luminumbra::simulation::OrderedEventBus& GetSimulationEventBus() noexcept {
        return m_simulationEventBus;
    }

    // Set the job system (must be called before CreateWorld/LoadWorld)
    void SetJobSystem(JobSystem* jobSystem) {
        m_jobSystem = jobSystem;
    }
    void SetRootPath(const std::string& root_path) {
        m_rootPath = root_path;
    }
    // Set before opening a world. Empty preserves storage beneath the runtime root.
    // World saves and catalog APIs share the <root>/worlds/saves layout.
    void SetSaveRootPath(const std::filesystem::path& save_root) {
        m_saveRootPath = save_root;
    }
    std::filesystem::path GetSaveRootPath() const;

private:
    // The awaiting body or the blocking caller keeps the stats until this has ended.
    Core::Steps SettleInitialSimulationSteps(std::vector<Vec3> anchors,
                                             BootSettleStats* stats,
                                             std::stop_token stop);
    [[nodiscard]] bool RegionalWaterEnabled() const {
        return m_activeRegionsEnabled && m_authorityProfile.regional_water;
    }
    // Advances regional water for one fixed tick; a no-op with active regions off.
    void UpdateRegionalWaterFromSimulation();
    struct AuthorityProfileTag {};
    // The single real constructor; the default and the test-only constructors delegate here.
    GameSession(const AuthorityProfileOptions& authority_profile, AuthorityProfileTag);

    void ApplyQueuedCommands(std::uint64_t tick);
    void RestartCommandTicks();
    void StoreCommandResults(Commands::TickResults results);

    struct SimulationSchedule;
    struct PlayModules;
    const AuthorityProfileOptions m_authorityProfile;
    friend class SessionPlayers;
    friend class SessionActions;
    SessionPlayers* m_sessionPlayers = nullptr; // while the actions module is registered
    std::shared_ptr<const luminumbra::game::ItemCatalogue> m_items;
    bool m_hadFarmingInventory = false;
    static bool AdmitItemRecords(std::span<const ComponentBlock> blocks,
                                 std::span<const body::HeldContinuation> custody,
                                 const GroundObjectStore& ground,
                                 std::span<const Containers::ContainerRecord> containers,
                                 const luminumbra::game::ItemCatalogue* items,
                                 std::uint64_t tick,
                                 std::uint64_t next_id,
                                 std::set<std::uint64_t>& identities,
                                 std::string& error,
                                 const SessionPlayers* players);
    bool AdoptCheckpoint(const std::shared_ptr<WorldPreparation>& prepared,
                         std::vector<ComponentBlock> components,
                         std::uint64_t tick);
    [[nodiscard]] std::string CarriedItems() const;
    // True when every tool and cell serial of the live world sits in exactly one place: the
    // ground, grips, visitors' hands and waiting drops, flights, packs (waiting ones too) and
    // placed containers. Checked before a save is published.
    [[nodiscard]] bool OwnedSerialsUnique() const;
    std::shared_ptr<PlayModules> m_playModules; // the schedule calls into it
    std::unique_ptr<SimulationSchedule> m_simulationSchedule;
    Commands::Registry m_simulationCommands;
    std::deque<Commands::HistoryEntry> m_commandResults;
    OwnerContinuationOptions m_continuationOptions;
    const std::vector<World::PlayerAvatar>* m_ownerAvatarSources = nullptr;
    std::optional<std::uint32_t> m_ownerRosterCount;
    bool m_ownerMovingAnchor = false;
    bool m_ownerWaterSmoke = false;
    Vec3 m_ownerOrigin{};
    Vec3 m_ownerAnchor{};
    std::uint64_t m_ownerStreamTick = 0;
    bool m_ownerAnchorSet = false;
    std::shared_ptr<Persistence::OwnerContinuation> m_restoredOwnerContinuation;
    [[nodiscard]] std::span<const Vec3> SimulationAnchors() const;
    void StepHostPhysics();
    void DisableFarWorldAuthorityProducer();
    std::shared_ptr<World::FarWorldAuthorityProducer> m_farWorldAuthorityProducer;
    std::uint64_t m_farWorldBindingEpoch = 0;
    bool m_farWorldSourceNeedsRefresh = false;
    // The world's own save, or the scratch directory that a restored copy was read from.
    [[nodiscard]] std::filesystem::path FarWorldSourceDirectory() const {
        return m_transientWorld ? m_restoredFrom : GetWorldSaveDir();
    }
    std::filesystem::path m_restoredFrom;
    luminumbra::simulation::SimBudgetTelemetry m_simBudgetTelemetry;
    Systems::DestructionSystem m_destruction;
    World::GrownTrunkTracker m_grownTrunks; // outlives its registry listeners
    bool m_registryExposed = false;
    std::size_t m_plantScopeDepth = 0;
    bool m_plantScanShared = false;
    SessionRegistry m_registry;
    struct FoliageStep;
    std::unique_ptr<FoliageStep> m_foliageStep;
    bool m_rebuildFoliageEachTick = false;
    std::unique_ptr<luminumbra::foliage::PlantTerrainCache> m_plantTerrainCache;
    luminumbra::ai::EcologyTuning m_ecologyTuning{}; // Defaults match compiled constants.
    luminumbra::ai::WildlifeFoliageTuning
        m_wildlifeFoliageTuning{}; // full-control: defaults preserved
    luminumbra::ai::ThirstTuning m_thirstTuning{};
    luminumbra::ai::ScavengingTuning m_scavengingTuning{};
    luminumbra::ai::ForagingParams m_foragingTuning{};
    luminumbra::ai::ReproductionTuning m_reproductionTuning{};
    float m_circadianAmplitude = 1.0f;
    float m_plantMutationRate = luminumbra::foliage::kPollinationMutationFrac;
    WorldMetadata m_metadata;
    std::uint32_t m_numericSeed = 0; // Resolved once when session metadata is adopted.
    std::uint64_t m_worldRevision = 0;
    bool m_transientWorld = false;
    void ResetWorldSystems();
    void RestoreWorldClock(const WorldClock& clock);
    void RestoreAmbientFieldsAtTick(std::uint64_t tick);
    bool SaveWorldMetadataTo(const std::filesystem::path& save_dir,
                             Persistence::CreatedWorldArtifacts* artifacts = nullptr,
                             const std::string* owner_bytes = nullptr,
                             const std::string& initial_components = {}) const;
    struct SaveMetadata;
    std::function<std::string()> m_sessionRecord;
    struct SaveSnapshot;
    struct PendingAutosave;
    std::unique_ptr<PendingAutosave> m_autosave;
    bool m_autosaveDeferred = false;
    void DrainAutosave();
    struct SaveCompletion;
    bool CaptureSaveOwners(std::optional<std::string>& owner) const;
    bool CaptureSave(SaveSnapshot& snapshot, SaveCompletion& completion, bool detached);
    static bool SavedPresetCompatible(const std::filesystem::path& save_dir,
                                      const std::string& canonical);
    static bool ClockConfigurationCompatible(const std::filesystem::path& save_dir, bool regions);
    bool SaveWorldStateToImpl(const std::filesystem::path& save_dir,
                              WorldStateSaveReport* report,
                              bool full_snapshot,
                              bool write_metadata);
    bool PrepareWorldMetadataTo(const std::filesystem::path& save_dir,
                                bool full_metadata,
                                std::string& bytes,
                                const std::string* owner_bytes = nullptr) const;
    friend class GameSessionGroundMetadataTest;
    friend class RuntimeCheckpoint;
    Persistence::AuthorityRuntimeHashes
    CaptureRuntimeHashes(bool composite,
                         bool sub,
                         Persistence::AuthoritySubHashMask requested,
                         Persistence::AuthorityHashWork* work);
    bool ReconcileWorldStateMetadataTo(const std::filesystem::path& save_dir,
                                       const std::string* owner_bytes = nullptr);
    struct LoadedWorldState;
    // The container part of ReadPreparedWorldState. True when the save has none.
    [[nodiscard]] static bool ReadPreparedContainers(const std::filesystem::path& save_dir,
                                                     const WorldPreparationOptions& options,
                                                     LoadedWorldState& state,
                                                     std::string& error,
                                                     const std::stop_token& stop);
    bool ReadWorldStateFrom(const std::filesystem::path& save_dir,
                            LoadedWorldState& state,
                            bool resetting_clock = false);
    static bool
    ReadPreparedWorldState(const std::filesystem::path& save_dir,
                           const WorldPreparationOptions& options,
                           LoadedWorldState& state,
                           std::string& error,
                           bool resetting_clock,
                           const std::stop_token& stop,
                           const luminumbra::fields::EnergyFieldState* current_energy = nullptr);
    bool AdoptCreatedWorld(WorldPreparation& prepared,
                           Persistence::CreatedWorldArtifacts* artifacts);
    // Adopts a load, with the saved avatars when the plan takes them from the save.
    bool AdoptWorldLoad(const std::shared_ptr<WorldPreparation>& prepared);
    // Leaves `out` alone when the save has no owners. Refusals name the reason in `prepared`.
    static bool ReadSavedBodyPlan(const std::filesystem::path& save_directory,
                                  const body::ContinuationPlan& plan,
                                  std::shared_ptr<const body::ContinuationPlan>& out,
                                  std::string& error);
    bool AdoptLoadedWorld(WorldPreparation& prepared);
    void InstallRockField();
    [[nodiscard]] bool PlantCollisionsSettled() const;
    [[nodiscard]] bool PublishGrownTrunks(std::optional<std::uint64_t> completed_tick = {});
    [[nodiscard]] Vec3 SpawnClearOfRocks(const Vec3& spawn) const;
    void AdoptWorldStateFrom(const std::filesystem::path& save_dir, LoadedWorldState& state);
    WorldClock m_worldClock;
    // Presentation persistence bookkeeping; excluded from disabled simulation hashes.
    std::optional<WorldCalendar> m_renderCalendar;
    void AttachRegionEditObserver();
    void RecordPersistenceSaveOutcome(bool ok, double elapsed_ms, std::uint64_t saved_tick = 0);
    std::size_t m_parkedBytesLimit = World::kDefaultParkedBytesLimit;
    std::int64_t m_lastSaveTick = -1;
    double m_lastSaveMs = 0.0;
    std::uint32_t m_saveFailures = 0;
    std::int64_t m_lastSaveFailureTick = -1;
    RegionSchedulerConfig m_regionSchedulerConfig;
    std::optional<RegionSchedulerConfig> m_regionSchedulerOverride;
    ActiveRegionLedger m_activeRegionLedger;
    void ReplaceActiveRegionLedger(ActiveRegionLedger ledger);
    std::vector<RegionKey> m_creatureOwners, m_nextCreatureOwners;
    void SyncCreatureRegions();
    void SyncCreatureRegionsWhen(bool enabled) {
        if (enabled)
            SyncCreatureRegions();
    }
    void PopulateActiveRegions();
    // Finds the generated water of a regional world. Empty in any other world.
    luminumbra::ai::FindWater GeneratedWaterFinder();
    luminumbra::ai::BirthGround CreatureBirthGround() const;
    void EnterCoarseSimulation(entt::entity entity);
    void AdvanceCreatureRegions();
    std::vector<Vec3> CreatureCollisionCandidates() const;
    std::vector<entt::entity>
    PrepareCreatureControllers(const luminumbra::ai::CreatureTickAdmission& admission);
    // Counts of one tick, each taken when an animal first crosses a border of its kind.
    struct CreatureCounts {
        std::map<RegionKey, std::size_t> regions;
        std::optional<luminumbra::ai::DistantPopulation> squares;
        std::vector<std::optional<std::size_t>> near_player;
    };
    std::size_t m_wildlifeDistanceChecks = 0;
    std::size_t m_wildlifePromotionPlaces = 0;
    std::size_t m_wildlifeCensusVisits = 0;
    std::size_t m_wildlifeMovementProbes = 0;
    std::set<entt::entity> CrowdedOutCreatures(std::span<const Vec3> anchors,
                                               std::map<entt::entity, Vec3>& promoted);
    // How often the owners are planned again after an animal was refused its square.
    static constexpr int kPromotionRounds = 2;
    std::vector<entt::entity>
    ReservePromotions(std::set<entt::entity>& owners,
                      std::map<entt::entity, Vec3>& promoted,
                      std::optional<luminumbra::ai::DistantPopulation>& census);
    bool MayRoam(entt::entity entity, const Vec3& from, const Vec3& to, CreatureCounts& counts);
    bool MoveCreature(entt::entity entity, const Vec3& proposed, CreatureCounts& counts);
    void StepCreatureControllers(std::span<const entt::entity> controllers, CreatureCounts& counts);
    // Flight of species with a flight block (ai/CreatureFlight.h): runs before the controllers.
    void StepCreatureFlight(luminumbra::ai::CreatureTickAdmission* admission,
                            bool persistent,
                            CreatureCounts& counts);
    // Puts a flyer that returns from the coarse tier back at its flight altitude.
    void RestoreFlightAltitude(entt::entity entity);
    // Death test shared with the decomposition stage; defined where the game-owned header lives.
    bool CreatureIsDead(entt::entity entity) const;
    // Advances persistent creature regions when any are owned; returns whether they are.
    bool AdvancePersistentCreatureRegions() {
        m_wildlifeDistanceChecks = 0;
        m_wildlifePromotionPlaces = 0;
        m_wildlifeCensusVisits = 0;
        m_wildlifeMovementProbes = 0;
        const bool persistent = m_activeRegionsEnabled && !m_creatureOwners.empty();
        if (persistent)
            AdvanceCreatureRegions();
        return persistent;
    }
    void AdvanceCoarseCreatures(luminumbra::ai::CreatureTickAdmission& admission);
    // Collects controller continuations only while persistent regions are owned.
    std::vector<entt::entity>
    PrepareCreatureControllersWhen(bool persistent,
                                   const luminumbra::ai::CreatureTickAdmission* admission) {
        return persistent ? PrepareCreatureControllers(*admission) : std::vector<entt::entity>{};
    }
    // Steps coarse creatures only while persistent regions are owned; a no-op otherwise.
    void AdvanceCoarseCreaturesWhen(bool persistent,
                                    luminumbra::ai::CreatureTickAdmission* admission) {
        if (persistent)
            AdvanceCoarseCreatures(*admission);
    }
    const luminumbra::ai::DistantPolicy* CreatureDistantPolicy(bool persistent) const {
        return persistent ? m_distantPolicy.get() : nullptr;
    }
    ActiveRegionLedger* CreatureRegionLedger(bool persistent) {
        return persistent ? &m_activeRegionLedger : nullptr;
    }
    bool PrepareContainerSave(const Ecs::EntityRegistrySnapshot& plants, std::string& bytes);
    bool PrepareTraceFieldSave(std::string& bytes) const;
    void ClearTraceObserverState();
    void ObserveTraceEvents(std::uint64_t tick,
                            std::span<const std::pair<std::uint64_t, Vec3>> movers);
    void AdvanceSimulatedTraces(std::uint64_t tick);
    bool PrepareCreatureSave(const Ecs::EntityRegistrySnapshot& plants, std::string& bytes);
    RegionSchedule m_regionSchedule;
    // Reused by the per-tick consumer gate so steady-state ticks allocate nothing.
    std::vector<std::uint64_t> m_consumerGateScratch;
    std::optional<std::vector<Vec3>> m_replicatedSimulationAnchors;
    // Walking input for collision preflight; only a counted tick publishes it to the ledger.
    std::optional<Vec3> m_pendingLocalSimulationAnchor;
    std::vector<RegionWork> m_regionWork;          // External inputs for the next schedule call.
    std::vector<RegionWork> m_regionCompletedWork; // Successful consumer work this tick.
    GroundObjectStore m_groundObjects;
    // Authoritative field state, staged with the other saved-world members.
    FieldPageState m_fieldPages;
    ScheduledFieldBuffers m_scheduledFieldBuffers; // Reused storage only.
    SimulatedTraceField m_traceField;
    ExploredAreaRecord m_exploredAreas;
    DiscoveredPlaces m_discoveredPlaces;
    PlaceSearchGate m_placeSearch; // Limits cost only.
    bool m_simulatedTracesEnabled = false;
    std::map<std::uint64_t, Vec3> m_traceMoverPrevious;
    std::map<std::uint64_t, std::uint8_t> m_traceFireStates;
    std::set<std::uint64_t> m_traceCaughtEntities;
    std::uint64_t m_groundObjectAdvanceCount = 0;
    std::uint64_t m_groundTerrainSamples = 0;
    std::optional<RegionSchedulerFault> m_regionFault;
    struct BodyViewSession;
    std::unique_ptr<BodyViewSession> m_bodyView;
    std::uint64_t m_bodyProbe = 0; // views reserved outside the roster step
    // Reads the ground around `anchor` without creating collision on any host.
    bool SampleBodyScene(const body::PathBox& box,
                         const Vec3& anchor,
                         body::CandidateSet& scene,
                         body::WorkBudget& work);
    bool AdmitBodySpawnAt(body::ContinuationPlan plan,
                          Vec3 anchor,
                          bool sampled,
                          body::RestoredBodies& out,
                          std::string& error);
    // One new body for `roster`, which it must not touch.
    bool AdmitPeerSpawn(const body::BodyRegistry& roster,
                        const body::BodyOwnerChange::Added& spawn,
                        body::RestoredBodies& out,
                        std::string& error);
    body::BodyRegistry m_bodyRoster;
    // Exactly one store owns each item: ground, flight, grip, visitor slot, pack, placed
    // container or pending placement. A request, reservation or staged copy owns nothing.
    // Ownership changes only at commit: the destination accepts (including consumption)
    // and the source retires together. Refusal keeps the source. Settle hand requests
    // before saving or disposing of a body, then commit one disposition per body.
    std::vector<body::HeldContinuation> m_bodyCustody;
    static bool StageBodyOwners(Systems::PhysicsSystem& physics,
                                const Persistence::OwnerContinuation& record,
                                const body::ContinuationPlan& plan,
                                const std::string& identity,
                                const GroundObjectStore& ground,
                                body::RestoredBodies& scratch,
                                std::string& error,
                                bool joining);
    void ResetBodyRoster();
    std::vector<BodyParticipant> m_bodyParticipants;
    std::unique_ptr<luminumbra::game::BipedRoster> m_bipeds; // one tick's stable module storage
    std::vector<body::BodyKey> m_bodyViewOwners;             // key order of the live reservation
    body::BodyStepResult m_lastBodyStep;
    // The last refusal written to the log, so a fault that repeats every tick is
    // named once. Cleared by any published step or roster reset. Never hashed or saved.
    struct LoggedRefusal {
        bool valid = false;
        body::RefusalReason reason = body::RefusalReason::None;
        body::SweepFault fault = body::SweepFault::None;
        body::BodyKey faulted;
    };
    LoggedRefusal m_loggedRefusal;
    // Distinct per-body isolations currently logged, so a permanent hold or
    // isolation logs once with its reason instead of staying silent or spamming.
    // Cleared per body on clean publish, removal or roster reset. Never hashed or saved.
    struct LoggedIsolation {
        body::BodyKey key;
        body::RefusalReason cause = body::RefusalReason::None;
        body::SweepFault fault = body::SweepFault::None;
        body::Isolation isolation = body::Isolation::None;
    };
    std::vector<LoggedIsolation> m_loggedIsolations;
    BodyHostTrace m_bodyTrace;
    BodyTickHooks m_bodyTickHooks;
    luminumbra::game::CombatReport m_bodyCombat;
    // The requests of this tick, and what follows each of them.
    std::vector<luminumbra::game::CombatSpend> m_handSpends;
    std::vector<ItemDestination> m_handSpendFollowUps;
    std::vector<body::BodyKey> m_meals;
    std::vector<luminumbra::game::CombatGift> m_handGifts;
    std::vector<luminumbra::game::CreatureStrike> m_strikes;
    std::vector<CombatEvents> m_combatLog;
    std::uint64_t m_combatSerial = 0;
    [[nodiscard]] std::vector<luminumbra::game::CombatTarget> CombatTargets() const;
    [[nodiscard]] std::vector<luminumbra::game::CombatTarget>
    CreaturesNear(std::span<const Vec3> around, double range_m) const;
    void LogCombat(const luminumbra::game::CombatReport& report, std::uint64_t tick);
    void HurtCreatureTarget(std::uint64_t id,
                            const body::BodyImpact& impact,
                            const std::array<std::int64_t, 3>& from_mm);
    [[nodiscard]] luminumbra::game::CombatProps PropsForCombat() const;
    // Both must outlive the result.
    [[nodiscard]] luminumbra::game::CombatWorld
    CombatScene(const std::vector<luminumbra::game::CombatTarget>& creatures,
                const luminumbra::game::CombatProps& props) const;
    std::vector<body::BodyKey> ApplyHands(const luminumbra::game::CombatReport& report);
    friend class BodyHealthModule;
    bool SettleHeldItem(const body::BodyKey& owner, ItemDestination accept);
    [[nodiscard]] bool HandsSettled() const;
    void ClearHandRequests();
    void CancelHandRequests(const body::BodyKey& owner);
    void ApplyToProps(const luminumbra::game::CombatReport& report);
    void ApplyCombat(const luminumbra::game::CombatReport& report, std::uint64_t tick);
    bool Release(GroundObject object, body::CustodyEvent& event);
    bool DropHeldItems(const body::BodyKey& owner);
    [[nodiscard]] bool GroundObjectsToSave(GroundObjectStore& store,
                                           const GroundNotifications& notifications) const;
    void HoldUnsteppedBodies(std::uint64_t tick);
    void ValidateBodyCommands(std::uint64_t tick, body::BodyStepResult* step = nullptr);
    bool PrepareLegacySimulationCollisions(std::uint64_t tick);
    bool PrepareBodyRosterView(std::uint64_t tick);
    // Steps every creature avatar that no shared body owns. A session without
    // physics has none.
    void StepCreaturePhysicsAvatars(const luminumbra::ai::CreatureTickAdmission* admission);
    void StepBodyRoster(std::uint64_t tick, const luminumbra::ai::CreatureTickAdmission* admission);
    void StepReadyBodies(std::uint64_t tick,
                         const luminumbra::ai::CreatureTickAdmission* admission);
    [[nodiscard]] const BodyParticipant* FindBodyParticipant(const body::BodyKey& key) const;
    RegionInputRejections m_regionInputRejections;
    void LatchRegionFault(std::uint64_t tick, std::string_view message) noexcept;
    // Publishes the water ownership a completed tick established, unless the host defers it.
    void SettleWaterAuthority(bool deferred);
    void RunRegionScheduler(std::uint64_t current_tick);
    std::optional<std::int64_t> GroundHeightMm(const GroundObject& object);
    [[nodiscard]] std::size_t PendingGroundBytes() const;
    // The one rule for an item that a hand lets go of: a placed item (despawn_after 0) ages out
    // like any dropped one. Used by PutGroundObject, which also takes a departing body's grip.
    void AgeLikeDropped(GroundObject& object) const;
    bool PutGroundObject(GroundObject object);
    std::uint64_t SpawnGroundObjectWithFlags(std::uint32_t type,
                                             std::int64_t x_mm,
                                             std::int64_t y_mm,
                                             std::int64_t z_mm,
                                             std::uint64_t despawn_after,
                                             std::uint32_t payload,
                                             std::uint16_t flags,
                                             std::optional<Containers::ItemState> state);
    void AdvanceGroundObjects(std::uint64_t tick);
    // Stage existing field authority; publish only after the tick's consumers and work succeed.
    [[nodiscard]] std::optional<FieldPageState> PrepareScheduledFieldPages(std::uint64_t tick);
    struct RegionalEnergyStep;
    void RunAgentStages(std::uint64_t current_tick,
                        luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                        const luminumbra::ai::CreatureTickAdmission* creature_admission,
                        FieldPageState* field_candidate);
    void RunCreatureStages(std::uint64_t current_tick,
                           luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                           luminumbra::ai::CreatureTickAdmission* creature_admission,
                           bool persistent_creatures,
                           std::span<const entt::entity> controllers,
                           SimulationTickTiming* timing);
    RegionalEnergyStep*
    RunFieldStages(std::uint64_t current_tick,
                   luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                   FieldPageState* field_candidate);
    void RunGrowthStages(std::uint64_t current_tick,
                         luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                         entt::registry& foliage_registry,
                         const RegionConsumerGate& foliage_gate,
                         bool elapsed_consumers);
    void RunEcologyStages(std::uint64_t current_tick,
                          luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                          entt::registry& foliage_registry,
                          const RegionConsumerGate& foliage_gate,
                          bool elapsed_consumers,
                          FoliageStep* foliage_step,
                          const Vec2& windXZ);
    void RunWildlifeStages(std::uint64_t current_tick,
                           luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                           entt::registry& foliage_registry,
                           const RegionConsumerGate& foliage_gate,
                           bool elapsed_consumers,
                           FoliageStep* foliage_step,
                           const Vec2& windXZ,
                           const luminumbra::ai::CreatureTickAdmission* creature_admission);
    std::unique_ptr<RegionalEnergyStep> m_regionalEnergyStep;
    [[nodiscard]] RegionalEnergyStep* AdvanceEnergy(std::uint64_t tick);
    void PublishRegionConsumers(FieldPageState* fields,
                                RegionalEnergyStep* energy,
                                bool defer_water_authority);
    void PublishRegionCompletedWork(RegionalEnergyStep* energy, bool defer_water_authority);
    void BindRegionalFieldQueries();
    [[nodiscard]] FieldPageView RegionalFields() const;
    [[nodiscard]] std::string RegionalAmbientHash(std::uint8_t channels, bool weather) const;
    [[nodiscard]] std::uint16_t SampleRegionalChannel(int channel, const Vec3& position) const;
    void ProjectRegionalWeather(std::uint64_t tick,
                                bool restoring = false,
                                const std::map<RegionKey, std::uint64_t>* work = nullptr);
    [[nodiscard]] std::map<RegionKey, std::uint64_t> AdvanceRegionalWeather(FieldPageState& fields,
                                                                            std::uint64_t tick);
    void StepRegionalWeather(FieldPageState* fields, std::uint64_t tick);
    void StageProceduralStorms(FieldPageState& fields, std::uint64_t tick);
    // Query-only view of this tick's candidate, cleared after publication or on fault recovery.
    const FieldPageState* m_regionalFieldView = nullptr;
    std::size_t m_regionalFieldActivationVisits = 0;
    bool m_regionalFieldsBound = false;
    void UpdateRegionalWeatherBoundaryOwner(RegionKey owner, const FieldPageState& fields);
    std::map<std::uint8_t, std::set<RegionKey>> m_regionalWeatherBoundaryOwners;
    std::map<std::uint8_t, std::set<RegionKey>> m_regionalAmbientOwners;
    std::map<RegionKey, std::uint8_t> m_regionalWeatherBoundaryShifts;
    std::size_t m_regionalWeatherScanCount = 0, m_regionalWeatherScheduleVisits = 0;
    std::size_t m_regionalWeatherProjectionVisitCount = 0;
    std::size_t m_regionalWeatherProjectionCount = 0;
    bool ActivateGroundRegion(const GroundObject& object);
    std::filesystem::path m_regionDurableDirectory;
    bool m_regionRequiresIndex = false;
    // Persisted anchor for ambient diagnostics and derived presentation grids.
    Vec3 m_ambientFieldAnchor{};
    std::string m_presetContentHash;
    // Exact canonical preset source, independent of dependency-content identity.
    std::string m_savedPresetJson;
    luminumbra::core::SystemConfig m_appliedSystemConfig =
        luminumbra::core::SystemConfig::Defaults();
    bool m_activeRegionsEnabled = true;
    std::size_t m_groundCacheRegions = 0;
    bool m_simulationBatchInProgress = false;
    bool CreateWorldInternal(const std::string& name,
                             const std::string& seed,
                             const std::string& worldType,
                             const std::string* customPresetJson,
                             bool transient,
                             Persistence::CreatedWorldArtifacts* artifacts,
                             TerrainPresetUse presetUse,
                             const std::string& requiredPresetContentHash = {});
    // Cap catch-up to 2 ticks/frame (default is 4) so a
    // single slow frame replays at most 2 sim ticks instead of 4 — halving the worst-case
    // TickSimulation spike. Scoped HERE (not the shared SimulationClock.h constant, which
    // SimulationClock_test pins at 4). Determinism-safe: over-cap ticks are already dropped (not
    // replayed) and the clamp NEVER fires under the fixed-dt headless oracle, so --smoke
    // run==replay is byte-identical.
    luminumbra::core::SimulationClock m_simulationClock{
        luminumbra::core::SimulationClock::kCanonicalTickRateHz, 2u};
    luminumbra::simulation::OrderedEventBus m_simulationEventBus;
    std::shared_ptr<Systems::SHIELD_WorldSystem> m_worldSystem;
    std::unique_ptr<DrinkingPlaces> m_drinkingPlaces; // derived from the terrain, never saved
    std::unique_ptr<Systems::WaterSystem> m_waterSystem;
    std::unique_ptr<Systems::WindFieldSystem> m_windFieldSystem;
    std::unique_ptr<Systems::WeatherSystem> m_weatherSystem;
    std::shared_ptr<const Systems::WeatherSchedule> m_weatherSchedule;
    std::unique_ptr<Systems::AetherFieldSystem> m_aetherFieldSystem;
    // The stateful energy layer. Null unless
    // sim.aether_state was enabled BEFORE CreateWorld/LoadWorld (explicit OFF —
    // null — byte-identical). unique_ptr so this header only needs the
    // forward declaration.
    std::unique_ptr<luminumbra::fields::EnergyFieldState> m_energyFieldState;
    std::unique_ptr<Luminumbra::scripting::LuaState> m_scriptState;
    bool m_aetherStateEnabled = true;
    std::unique_ptr<luminumbra::ai::ScentField> m_scentField;
    std::vector<ScentCell> m_scentCapture;
    ScentChangeBuffers m_scentChangeBuffers;
    std::unique_ptr<FieldPageState> m_scentCandidate;
    mutable luminumbra::ai::detail::NearScentDueCache<RegionKey> m_scentDueCache;
    mutable bool m_scentDueCacheValid = false;
    bool m_scentRecenterPending = false;
    bool m_regionalWeatherParticipating = false;
    // Immutable species definitions shared with the captured dependency snapshot.
    // Only the forward declaration is needed for the header-only parsing registry.
    std::shared_ptr<const luminumbra::ai::CreatureSpeciesRegistry> m_speciesTable;
    std::shared_ptr<const luminumbra::ai::DistantPolicy> m_distantPolicy;
    std::shared_ptr<const Containers::ContainerTables> m_containerTables;
    RockFieldSource m_rockFieldSource;
    SceneSolidSource m_sceneSolidSource;
    bool m_rockKitRequired = false;
    std::uint64_t m_gameTablesDigest = 0;
    // Living-world substrate fields (lazily created when a participant first opts in, so a world
    // with none stays byte-identical). Anchored at the spawn point with a fixed grid extent.
    std::unique_ptr<luminumbra::foliage::SoilGrid> m_soilGrid;
    std::unique_ptr<luminumbra::foliage::IrrigationGrid> m_irrigationGrid;
    JobSystem* m_jobSystem = nullptr;

    // Generate a unique world ID
    static std::string GenerateWorldId();
    std::unique_ptr<Systems::PhysicsSystem> m_physicsSystem;
    std::string m_worldOpenError;
    // False for fresh, incomplete, or fatally refused snapshot adoption. Operation
    // diagnostics alone never change this; only coherent adoption enables it.
    bool m_worldUsable = false;
    std::size_t m_lastLoadedChunkCount = 0;
    bool m_restoredWorldSnapshot = false;
    std::optional<std::vector<IVec3>> m_preparedInitialChunks;
    std::vector<std::filesystem::path> m_requiredClientAssets;
    WorldgenContentRoots m_contentRoots;

    // Convert string seed to numeric seed
    static uint32_t StringToSeed(const std::string& seedStr);
    void InitializeScentField(const Vec3& anchor);
    // Construct the stateful energy layer iff
    // m_aetherStateEnabled (called at CreateWorld/LoadWorld after the
    // re-derivable aether system exists). OFF -> stays null -> byte-identical.
    void InitializeEnergyFieldState();
    // Persist the layer's record beside the chunk save (null/all-zero -> no
    // file). Serialize normalizes, which is state-idempotent at save time.
    void ApplyWeatherRainWiring();     // Wires weather to rain when opted in.
    void ApplyWaterResolutionWiring(); // Raises the water solver to High when opted in.
    bool m_finiteHydrologyEnabled = true;
    bool m_waterHighResEnabled = true;      // See SetWaterHighResEnabled.
    bool m_weatherRainEnabled = true;       // See SetWeatherRainEnabled.
    std::int32_t m_weatherRainScaleMm = 25; // Millimetres per tick at full precipitation.
    bool m_weatherEventsEnabled = true;     // See SetWeatherEventsEnabled.
    [[nodiscard]] float ScentDomainOrigin(bool x_axis) const;
    [[nodiscard]] RegionKey ScentCellOwner(int x, int z) const;
    [[nodiscard]] bool ScentOwnerDue(RegionKey owner) const;
    [[nodiscard]] bool ScentEdgeOpen(int x, int z, int nx, int nz) const;
    void RefreshScentDueCache() const;
    void RebaseForagingCells(int dx, int dz);
    void RestoreRegionalScent();
    void CaptureRegionalScent(FieldPageState*& fields);
    bool AdvanceNearScent(FieldPageState*& fields);
    bool HasScentBorderWork() const;
    bool HasScentParticipants(bool require_due = true) const;
    void AssignPlantIdentity(entt::registry& registry, entt::entity plant);
    bool AdmitRosterReplacement(LoadedWorldState& saved);
    std::string m_rootPath;
    std::filesystem::path m_saveRootPath;
};

} // namespace Luminumbra::world
