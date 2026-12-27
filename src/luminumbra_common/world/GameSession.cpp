#include "GameSession.h"

#include "../ai/CreatureBrain.h"
#include "../ai/CreaturePersistence.h"
#include "../ai/DistantPolicy.h"
#include "../components/CreatureComponents.h"
#include "../components/CropLifecycleComponents.h"
#include "../components/ForagingComponents.h"
#include "../containers/ContainerPersistence.h"
#include "../core/ModuleRegistry.h"
#include "../core/PhaseScheduler.h"
#include "../core/Profiler.h"
#include "../core/SystemConfig.h"
#include "../game/BipedRoster.h"
#include "../game/ItemCatalogue.h"
#include "../game/ItemDrop.h"
#include "../game/RuntimeCheckpoint.h"
#include "../game/SessionWorld.h"
#include "../persistence/DestructionPersistence.h"
#include "../persistence/PublicationFilesystem.h"
#include "../persistence/SimulationPendingState.h"
#include "../persistence/WorkerBoundary.h"
#include "../simulation/SimBudgetTelemetry.h"
#include "ActiveRegionLedger.h"
#include "AuthorityHashState.h"
#include "Chunk.h"
#include "DrinkingPlaces.h"
#include "FarWorldAuthorityProducer.h"
#include "GrownTrunks.h"
#include "HunterAttacks.h"
#include "LandmarkStart.h"
#include "MarchingCubes.h"
#include "Residents.h"
#include "StormReloadAccess.h"
#include "SurfaceWorkBudget.h"
#include "TerrainCollision.h"
#include "TerrainSpawn.h"
#include "entt/entity/fwd.hpp"
#include "entt/entt.hpp"
#include "luminumbra/core/Types.h"
#include "nlohmann/json_fwd.hpp"

#include "../ai/CircadianSystem.h" // Diurnal and nocturnal activity.
#include "../ai/CreatureBrainSystem.h"
#include "../ai/CreatureReproductionSystem.h" // Generational evolution.
#include "../ai/CreatureTickAdmission.h"
#include "../ai/DecompositionSystem.h" // Releases nutrients after death.
#include "../ai/EcologyHash.h"
#include "../ai/EcologyTuningConfig.h"
#include "../ai/ForagingSystem.h"  // ant-trail foraging (Deneubourg double-bridge)
#include "../ai/HerdAlarmSystem.h" // Collective-vigilance alarm.
#include "../ai/InstinctLocomotionSystem.h"
#include "../ai/InstinctSystem.h"
#include "../ai/LifespanSystem.h"  // Age and starvation mortality.
#include "../ai/MigrationSystem.h" // Seasonal migration drive.
#include "../ai/PerceptionSystem.h"
#include "../ai/PredatorPackSystem.h" // Pack flanking coordination.
#include "../ai/ScavengingSystem.h"   // Converts carcasses into scavenger food.
#include "../ai/ScentDepositSystem.h"
#include "../ai/ScentField.h"
#include "../ai/ScentFieldGates.h"
#include "../ai/ScentSteeringSystem.h"
#include "../ai/SimTuningConfig.h"
#include "../ai/SteeringConsumer.h" // Blends steering biases into desired motion.
#include "../ai/StimulusChannels.h"
#include "../ai/TerritorySystem.h"       // Home territory and homing bias.
#include "../ai/ThirstSystem.h"          // Water seeking and drinking.
#include "../ai/WildlifeFoliageSystem.h" // Grazing and trampling.
#include "../animation/AnimationRuntime.h"
#include "../components/AlarmComponents.h"
#include "../components/CircadianComponents.h"
#include "../components/CombustionComponents.h"
#include "../components/CoreComponents.h"
#include "../components/DecayComponents.h"
#include "../components/DiseaseComponents.h"
#include "../components/GrazeableComponent.h"
#include "../components/InstinctComponents.h"
#include "../components/IrrigationComponents.h"
#include "../components/MigratoryComponents.h"
#include "../components/MortalComponents.h"
#include "../components/PackHunterComponents.h"
#include "../components/PlantComponents.h"
#include "../components/PollinationComponents.h"
#include "../components/SoilComponents.h"
#include "../components/TerritoryComponents.h"
#include "../core/CaptureContentPaths.h"
#include "../core/FilesystemPath.h"
#include "../core/JobSystem.h"
#include "../core/Log.h"
#include "../fields/EnergyFieldState.h"
#include "../persistence/ComponentMember.h"
#include "../persistence/CreatedWorldArtifacts.h"
#include "../persistence/DiscoveredPlacesPersistence.h"
#include "../persistence/ExploredAreaPersistence.h"
#include "../persistence/PlantPersistence.h"
#include "../persistence/SaveTransaction.h"
#include "../persistence/SavedEnergyInput.h"
#include "../persistence/SavedJsonAdmission.h"
#include "../persistence/SavedWorldCatalog.h"
#include "../persistence/TraceFieldPersistence.h"
#include "../persistence/WorldClockAuthority.h"
#include "../persistence/WorldPersistenceRoundtrip.h" // Persistence::StableChecksum (ComputeScentSubHash)
#include "../persistence/WorldSaveService.h"
#include "../scripting/LuaState.h"
#include "../simulation/SimWorkCounters.h"
#include "../systems/AetherFieldSystem.h"
#include "../systems/CropLifecycleSystem.h"
#include "../systems/FarmingSystem.h"
#include "../systems/FieldEmitterSystem.h" // Gathers field-emitter deposits.
#include "../systems/FireSpreadSystem.h"   // Fire propagation.
#include "../systems/FoliageRegistryStage.h"
#include "../systems/IrrigationSystem.h" // Soil-moisture irrigation.
#include "../systems/PhysicsSweepGather.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/PlantCoarse.h"
#include "../systems/PlantDiseaseSystem.h" // Plant disease propagation.
#include "../systems/PlantGrowthSystem.h"  // Plant growth tick.
#include "../systems/PlantTerrainCache.h"
#include "../systems/PollinationSystem.h" // Cross-pollination.
#include "../systems/RegionalFoliage.h"
#include "../systems/RegionalWater.h"
#include "../systems/SHIELD_WorldSystem.h" // This includes TerrainGenParams
#include "../systems/SoilNutrientSystem.h" // Soil-nutrient cycling.
#include "../systems/WaterSystem.h"
#include "../systems/WeatherEventSystem.h" // Pure deterministic weather-event schedule.
#include "../systems/WeatherSystem.h"
#include "../systems/WindFieldSystem.h"
#include "TerrainPresetLoader.h"
#include "TraceWalkers.h"
#include "WorldStreamingState.h"
#include "entt/entity/entity.hpp"
#include "nlohmann/json.hpp" // For parsing JSON
#include <array>
#include <atomic>
#include <cmath> // std::floor (energy-layer anchor quantization)
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <functional>
#include <future>
#include <ios>
#include <limits>
#include <map>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

#include <algorithm> // explicit: stabilise std template instantiation for entt storage helpers
#include <array>
#include <bit>
#include <chrono>

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <iterator> // (GCC-15 vague-linkage: must be visible at the GrazeableComponent storage
#include <memory>   //  instantiation point, else std::__advance/iter_move get externalized)
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

// A using-declaration to make the code cleaner. This brings the struct into the current scope.
using Luminumbra::Systems::TerrainGenParams;

namespace {
bool CompleteContinuationChunk(const Luminumbra::Chunk& chunk) {
    constexpr std::size_t lattice = static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_X + 1) *
                                    (Luminumbra::CHUNK_SIZE_Y + 1) * (Luminumbra::CHUNK_SIZE_Z + 1);
    constexpr std::size_t heights =
        static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_X + 1) * (Luminumbra::CHUNK_SIZE_Z + 1);
    return (chunk.sdf_data.empty() || chunk.sdf_data.size() == lattice) &&
           (chunk.heightmap_data.empty() || chunk.heightmap_data.size() == heights);
}
bool PrepareContinuationResidency(Luminumbra::WorldStreamingState& chunks,
                                  const std::vector<Luminumbra::ChunkID>& residents,
                                  const std::vector<Luminumbra::IVec3>& inventory,
                                  const std::stop_token& stop,
                                  std::string& error) {
    // At most 8192 exact residents; payload sizes were admitted by the shared reader.
    for (const auto id : residents) {
        if (stop.stop_requested()) {
            error = "Saved-world validation cancelled.";
            return false;
        }
        const auto chunk = chunks.find_chunk(id);
        if (!chunk || !CompleteContinuationChunk(*chunk)) {
            error = "Saved-input admission refused: missing or partial resident chunk.";
            return false;
        }
    }
    // The reader can stage repaired cold water flags (within its 256 MiB budget).
    // Every such chunk is in the admitted inventory. Retire those staging handles
    // without copying the chunk store; their payloads remain in cold inventory.
    for (const auto& coords : inventory) {
        if (stop.stop_requested()) {
            error = "Saved-world validation cancelled.";
            return false;
        }
        const auto id = Luminumbra::Chunk::calculate_id(coords);
        if (!std::binary_search(residents.begin(), residents.end(), id)) {
            chunks.erase_chunk(id);
        }
    }
    return true;
}

std::span<const Luminumbra::Vec3>
RegionalWaterAnchors(const std::optional<std::vector<Luminumbra::Vec3>>& replicated,
                     const std::optional<Luminumbra::Vec3>& local) {
    if (replicated) {
        return *replicated;
    }
    if (local) {
        return {&*local, 1};
    }
    return {};
}

constexpr float kSpawnEyeHeight = 1.95f;

// A world whose preset derives its start by search keeps the start it was created with. Site
// rules (rocks, plants, loose props clear a circle around the start) read the start from the
// world, so the recorded spawn point is pinned there: retuning the search later cannot move a
// saved world's start or the sites around it. Worlds without the rule are untouched.
void PinRecordedStart(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                      const std::optional<Luminumbra::Vec3>& spawn_point) {
    const auto& params = world.get_params();
    if (!spawn_point || !params.start.enabled ||
        params.surface_sampling_revision < Luminumbra::Systems::kClimateTerrainRevision)
        return;
    auto recorded = std::make_shared<Luminumbra::World::StartChoice>();
    recorded->position = {spawn_point->x, spawn_point->y - kSpawnEyeHeight, spawn_point->z};
    recorded->recorded = true;
    world.RecordStart(std::move(recorded));
}
constexpr int kScentFieldCells = 128;
constexpr int kScentFieldChannels = 4;
constexpr float kScentCellSize = 1.0f;
constexpr double kScentDiffusionRate = 0.25;
constexpr std::size_t kScentDiffusionIterations = 4;
constexpr double kScentEvaporation = 0.05;
constexpr double kScentTauMin = Luminumbra::world::FieldPageState::kScentFloor;
constexpr double kScentTauMax = 1.0e6;
//  scent wind-advection strength. 0 = OFF -> ScentField::Step skips advection. Tuned ON at 1.0
// (advect at the TRUE wind velocity — the physically-correct semi-Lagrangian drift) so scent drifts
// downwind and a predator can track prey up-wind. Only worlds with scent/forager participants carry
// a scent field, so the canonical empty roster is still byte-identical (default --smoke unchanged);
// the populated PopulatedWorldReplay gate stays run==replay (deterministic double math), so no
// literal re-pin.
constexpr double kScentWindAdvectionScale = 1.0;

// Const views do not instantiate storage or change registry iteration order.
template<typename... Components>
std::uint64_t SimParticipantCount(const entt::registry& registry) {
    const auto view = registry.view<const Components...>();
    return static_cast<std::uint64_t>(std::distance(view.begin(), view.end()));
}

void AddValidationError(Luminumbra::world::WorldConfigValidationResult& result, std::string error) {
    result.errors.push_back(std::move(error));
    result.ok = false;
}

bool IsSafeWorldType(const std::string& world_type) {
    return !world_type.empty() && world_type.find("..") == std::string::npos &&
           world_type.find('/') == std::string::npos && world_type.find('\\') == std::string::npos;
}

fs::path RuntimeRoot(const std::string& root_path) {
    return root_path.empty() ? fs::path(".") : fs::path(root_path);
}

fs::path PresetPathFor(const std::string& root_path, const std::string& world_type) {
    return RuntimeRoot(root_path) / "worlds" / "atlas" / "presets" / (world_type + ".json");
}

// Clamp generation params to sane invariants BEFORE building the world system. The preset loader
// validates current worlds. Keep legacy save clamping intact since a customized (or hand-edited)
// preset can still carry octaves=0, negative amplitude, persistence outside (0,1], etc., which are
// degenerate/UB in the noise backend. This runs on both the create and load paths so
// headless/server generation is protected too.
void ClampTerrainParams(TerrainGenParams& p) {
    p.octaves = std::clamp(p.octaves, 1, 12);
    if (p.surface_sampling_revision < Luminumbra::Systems::kClimateTerrainRevision)
        p.persistence = std::clamp(p.persistence, 0.05f, 1.0f);
    p.lacunarity = std::max(p.lacunarity, 1.0f);
    p.base_frequency = std::max(p.base_frequency, 1e-5f);
    p.base_amplitude = std::max(p.base_amplitude, 0.0f);
    p.peaks_amplitude = std::max(p.peaks_amplitude, 0.0f);
    p.peaks_frequency = std::max(p.peaks_frequency, 1e-5f);
    p.domain_warp_amplitude = std::max(p.domain_warp_amplitude, 0.0f);
    p.hydro_iterations = std::max(p.hydro_iterations, 0);
    p.cliff_step = std::max(p.cliff_step, 0.0f);
}

float ScentOriginFor(float anchor) {
    return anchor - (static_cast<float>(kScentFieldCells) * kScentCellSize * 0.5f);
}

void RemoveCreatureAvatar(Luminumbra::world::GameSession& session,
                          entt::registry& registry,
                          entt::entity entity) {
    if (auto* physics = session.GetPhysicsSystem()) {
        physics->remove_avatar_character(
            registry.get<Luminumbra::Components::CreaturePhysicsComponent>(entity).avatar_index);
    }
}
// Skip body-owned entities throughout the legacy bridge. The avatar pool
// still steps once even if every physics creature belongs to the roster.
bool StepCreatureAvatars(entt::registry& registry,
                         std::span<const Luminumbra::world::Resident> residents,
                         Luminumbra::Systems::PhysicsSystem& physics,
                         const luminumbra::ai::CreatureTickAdmission* admission,
                         std::span<const Luminumbra::world::GameSession::BodyParticipant> roster,
                         const luminumbra::ai::CreatureSpeciesRegistry* species,
                         bool natural_lives,
                         float dt) {
    namespace Comp = Luminumbra::Components;
    auto view =
        registry.view<Comp::CreaturePhysicsComponent,
                      Comp::CreatureComponent,
                      Comp::TransformComponent>(entt::exclude<Comp::CreatureRegionComponent>);
    if (view.begin() == view.end()) {
        return false;
    }
    std::vector<entt::entity> entities(view.begin(), view.end());
    std::sort(entities.begin(), entities.end(), [](entt::entity a, entt::entity b) {
        return entt::to_integral(a) < entt::to_integral(b);
    });
    if (!roster.empty()) {
        std::erase_if(entities, [roster](entt::entity entity) {
            using Participant = Luminumbra::world::GameSession::BodyParticipant;
            return std::ranges::find(roster, entity, &Participant::entity) != roster.end();
        });
    }
    // Release all resuming capsules before any new freeze can consume their
    // slots. Both passes visit only the participating physics creatures.
    // An airborne flyer is moved by the flight step: its capsule waits, parked at the creature,
    // until it lands and is released at the landing spot like any resuming creature.
    const auto airborne = [&registry](entt::entity entity) {
        return Comp::CreatureIsAirborne(registry.try_get<Comp::CreatureFlightComponent>(entity));
    };
    for (auto entity : entities) {
        if ((!admission || admission->Allows(entity)) && !airborne(entity)) {
            physics.set_avatar_frozen(view.get<Comp::CreaturePhysicsComponent>(entity).avatar_index,
                                      false,
                                      view.get<Comp::TransformComponent>(entity).position);
        }
    }
    for (auto entity : entities) {
        const auto& creature = view.get<Comp::CreatureComponent>(entity);
        const auto& motor = view.get<Comp::CreaturePhysicsComponent>(entity);
        const bool denied = (admission && !admission->Allows(entity)) || airborne(entity);
        if (denied) {
            physics.set_avatar_frozen(
                motor.avatar_index, true, view.get<Comp::TransformComponent>(entity).position);
        }
        // The wish is an adult velocity; the stage speed is applied here, once.
        const float stage = luminumbra::ai::GrowthSpeedOf(registry, entity, species, natural_lives);
        physics.set_avatar_wish_velocity(
            motor.avatar_index,
            denied ? glm::vec2(0.0f) : glm::vec2(creature.wish_x * stage, creature.wish_z * stage));
    }
    physics.update_avatars(dt);
    for (auto entity : entities) {
        if ((admission && !admission->Allows(entity)) || airborne(entity)) {
            continue;
        }
        const auto& motor = view.get<Comp::CreaturePhysicsComponent>(entity);
        auto& position = view.get<Comp::TransformComponent>(entity).position;
        const auto proposed = physics.get_avatar_position(motor.avatar_index);
        if (Luminumbra::world::Residents::Blocks(residents, position, proposed)) {
            physics.set_avatar_frozen(motor.avatar_index, true, position);
            continue;
        }
        position = proposed;
        registry.patch<Comp::TransformComponent>(entity);
    }
    return true;
}
} // namespace

namespace Luminumbra::world {

bool GameSession::PrepareInitialSimulation(int surface_radius,
                                           int collision_radius,
                                           const std::stop_token& stop) {
    return PrepareInitialSimulationSteps(surface_radius, collision_radius, stop).run();
}

Core::Steps GameSession::PrepareInitialSimulationSteps(int surface_radius,
                                                       int collision_radius,
                                                       std::stop_token stop) {
    if (stop.stop_requested() || !m_worldSystem || !m_physicsSystem ||
        !World::SurfaceRadiiSupported(surface_radius, collision_radius)) {
        co_return false;
    }
    const bool loaded =
        RestoredOwnerContinuation() || RestoredWorldSnapshot() || GetLastLoadedChunkCount() > 0;
    struct WaterPauseGuard {
        Systems::SHIELD_WorldSystem& world;
        bool loaded;
        ~WaterPauseGuard() {
            if (loaded)
                world.SetWaterBootPaused(false);
        }
    } pause_guard{*m_worldSystem, loaded};
    if (loaded)
        m_worldSystem->SetWaterBootPaused(true);
    if (!RestoredOwnerContinuation() &&
        !co_await m_worldSystem->PrepareSurfaceNear(m_metadata.spawnPoint,
                                                    m_physicsSystem.get(),
                                                    surface_radius,
                                                    collision_radius,
                                                    -1,
                                                    stop)) {
        co_return false;
    }
    BootSettleStats stats;
    if (!co_await SettleInitialSimulationSteps({}, &stats, stop))
        co_return false;
    if (loaded)
        m_worldSystem->SetWaterBootPaused(false);
    m_worldSystem->sync_water_authority();
    co_return true;
}

bool GameSession::SettleInitialSimulation(const std::vector<Vec3>& anchors,
                                          BootSettleStats& stats,
                                          const std::stop_token& stop) {
    return SettleInitialSimulationSteps(anchors, &stats, stop).run();
}

Core::Steps GameSession::SettleInitialSimulationSteps(std::vector<Vec3> anchors,
                                                      BootSettleStats* out,
                                                      std::stop_token stop) {
    auto& stats = *out;
    if (stop.stop_requested() || !m_worldSystem || !m_physicsSystem)
        co_return false;
    auto* ws = m_worldSystem.get();
    auto* phys = m_physicsSystem.get();
    const auto* continuation = RestoredOwnerContinuation();
    const bool water_loaded_from_save =
        continuation || RestoredWorldSnapshot() || GetLastLoadedChunkCount() > 0;
    const bool regional_boot = RegionalWaterEnabled();
    // Regional boot uses the shipping selector and cell budget, on a transient
    // uncounted timeline. Only canonical columns participate; render layers
    // continue to query those columns without acquiring their own water payloads.
    ActiveRegionLedger boot_ledger;
    std::uint64_t boot_tick = 0;
    std::set<ChunkID> boot_water_columns;
    // Anchor-ring and explicit-source columns of the same selections. A column that only
    // the crest list selected can drop out again when its owner region leaves the active set
    // during boot, so it never counts against fresh-boot readiness.
    std::set<ChunkID> boot_anchor_columns;
    const auto select_boot_columns = [&](std::span<const Vec3> boot_anchors,
                                         const ActiveRegionLedger& ledger) {
        const auto all = Systems::RegionalWater::SelectColumns(
            boot_anchors, {}, ledger, ws->waterfall_crest_columns());
        boot_water_columns.insert(all.ids.begin(),
                                  all.ids.begin() + static_cast<std::ptrdiff_t>(all.size));
        const auto ring = Systems::RegionalWater::SelectColumns(boot_anchors, {}, ledger);
        boot_anchor_columns.insert(ring.ids.begin(),
                                   ring.ids.begin() + static_cast<std::ptrdiff_t>(ring.size));
    };
    const std::vector<Vec3> spawn_anchor{m_metadata.spawnPoint};
    const auto& settle_anchors = anchors.empty() ? spawn_anchor : anchors;
    if (regional_boot && water_loaded_from_save && m_worldClock.can_advance(1)) {
        const auto projected_anchors = anchors.empty() && m_replicatedSimulationAnchors
                                           ? std::span<const Vec3>(*m_replicatedSimulationAnchors)
                                           : std::span<const Vec3>(settle_anchors);
        if (projected_anchors.size() > Systems::RegionalWater::kMaxSimulationAnchors) {
            throw std::invalid_argument("Regional water simulation input cap exceeded");
        }
        // Project first-tick anchor admission on a private ledger, preserving an
        // explicitly empty published list. Without one, retain the spawn fallback.
        // Restored records can be absent or Frozen until that schedule wakes them.
        // The copy is bounded by kMaxRegions; selection by
        // RegionalWater::kMaxSimulationAnchors rings plus kMaxSimulationSources
        // explicit source/crest columns.
        boot_ledger = m_activeRegionLedger;
        boot_ledger.schedule(WorldClock(m_worldClock.tick() + 1, m_worldClock.calendar()),
                             std::optional<std::span<const Vec3>>(projected_anchors),
                             {},
                             [this](RegionKey key) {
                                 // Remote budget transitions cannot affect anchor admission. Their
                                 // hypothetical digests are never inspected or published by boot.
                                 return m_activeRegionLedger.records().at(key).frozen_digest;
                             });
        select_boot_columns(projected_anchors, boot_ledger);
    }
    std::uint64_t legacy_water_cells_stepped = 0;
    const auto settle_water = [&] {
        if (!regional_boot && m_waterSystem) {
            // stream_once has just executed the legacy update. Sample before the exact
            // sleeping continuation can reset its last-update work counter to zero.
            // At most 290 passes, each bounded by resident chunks with grids <= 32x32.
            legacy_water_cells_stepped += m_waterSystem->cells_stepped_last_update();
        }
        if (!regional_boot || !m_waterSystem)
            return;
        const auto schedule = boot_ledger.schedule(
            WorldClock(++boot_tick), std::optional<std::span<const Vec3>>(settle_anchors));
        select_boot_columns(settle_anchors, boot_ledger);
        std::vector<RegionWork> completed;
        m_waterSystem->UpdateRegionalFromSimulation(
            m_registry, settle_anchors, boot_ledger, schedule, completed);
        const auto& visits = m_waterSystem->regional_work().visits;
        // At most RegionalWater::kMaxSimulationColumns unique columns, as
        // enforced by the regional executor before admission and allocation.
        boot_water_columns.insert(visits.begin(), visits.end());
    };
    const auto water_snapshot = [&] {
        if (!regional_boot)
            return ws->snapshot_streamed_chunks();
        std::vector<std::shared_ptr<Chunk>> columns;
        columns.reserve(boot_water_columns.size());
        for (const auto id : boot_water_columns)
            columns.push_back(ws->inspect_water_column(Chunk::decode_id(id)));
        return columns;
    };
    // Crest-only columns are admitted opportunistically: they are settled as far as the
    // funded windows reach, but a column whose owner region left the active set during boot
    // is never initialized and must not fail readiness.
    const auto is_boot_crest_only = [&](ChunkID id) {
        const auto& crest = ws->waterfall_crest_columns();
        return !boot_anchor_columns.contains(id) &&
               std::binary_search(crest.begin(), crest.end(), id);
    };
    // Count the uninitialized columns that readiness requires. In a regional boot the
    // snapshot lists boot_water_columns in order; crest-only entries go to `crest_pending`.
    const auto count_uninited = [&](const std::vector<std::shared_ptr<Chunk>>& chunks,
                                    std::size_t& crest_pending) {
        std::size_t required = 0;
        crest_pending = 0;
        auto id_it = boot_water_columns.begin();
        for (const auto& c : chunks) {
            const bool crest_only = regional_boot && is_boot_crest_only(*id_it);
            if (regional_boot)
                ++id_it;
            if (c && c->has_water_sim.load(std::memory_order_acquire))
                continue;
            if (crest_only)
                ++crest_pending;
            else
                ++required;
        }
        return required;
    };
    const auto update_world = [&] {
        if (anchors.empty()) {
            ws->update(
                m_registry, continuation ? continuation->anchor : m_metadata.spawnPoint, phys);
        } else {
            ws->update(m_registry, anchors, phys);
        }
    };
    // Residency: at most 400 streaming barriers, ending after eight stable counts.
    // Each update retains the streamer's existing radius/chunk budgets; snapshots
    // visit only that bounded resident set. No counted simulation ticks run here.
    std::size_t last_count = static_cast<std::size_t>(-1);
    int stable = 0;
    for (int i = 0; !continuation && i < 400 && stable < 8; ++i) {
        if (stop.stop_requested())
            co_return false;
        co_yield Core::Steps::Pause{};
        update_world();
        co_await ws->SettleStreamingJobs();
        const std::size_t count = ws->snapshot_streamed_chunks().size();
        stable = (count == last_count) ? stable + 1 : 0;
        last_count = count;
    }
    // Wet/dry seams can perpetually wake neighbours. Bound fresh boot work.
    // Loaded/continued water must not advance.
    int settle_iters = 0;
    if (!continuation && !water_loaded_from_save) {
        ws->SetWaterBootSettleMode(true);
        struct SettleModeGuard {
            Systems::SHIELD_WorldSystem& world;
            Systems::WaterSystem* regional_water;
            ~SettleModeGuard() {
                world.SetWaterBootSettleMode(false);
                if (regional_water)
                    regional_water->ResetRegionalTimeline();
            }
        } settle_guard{*ws, regional_boot ? m_waterSystem.get() : nullptr};
        // 2a: init the full backlog (boot mode seeds ALL pending per update; the
        // loop tolerates late streamers). Bounded.
        constexpr int kInitSettleCap = 50;
        std::size_t uninited_now = 0;
        for (int i = 0; i < kInitSettleCap; ++i) {
            ++settle_iters;
            if (stop.stop_requested())
                co_return false;
            co_yield Core::Steps::Pause{};
            update_world();
            co_await ws->SettleStreamingJobs();
            settle_water();
            std::size_t crest_pending = 0;
            uninited_now = count_uninited(water_snapshot(), crest_pending);
            if (uninited_now == 0)
                break;
        }
        // 2b: perpetual springs keep adding water after the generated basins have
        // been seeded. Give them the full 120-pass sleep window plus 96 passes for
        // spreading and seams. Keep the longer budget for other water schedules.
        constexpr int kPostInitSettleTicks = 240;
        constexpr int kRiverPostInitSettleTicks = 216;
        const bool river_boot = !regional_boot && uninited_now == 0 && m_waterSystem &&
                                m_waterSystem->HasPerpetualBootRiver(m_registry);
        const int post_init_ticks = river_boot ? kRiverPostInitSettleTicks : kPostInitSettleTicks;
        // Exact sleeping continuation can only reproduce the remaining suffix
        // of the selected budget. Live flow always executes the entire budget.
        for (int i = 0; i < post_init_ticks; ++i) {
            ++settle_iters;
            if (stop.stop_requested())
                co_return false;
            co_yield Core::Steps::Pause{};
            update_world();
            co_await ws->SettleStreamingJobs();
            settle_water();
            const auto skipped = static_cast<std::uint64_t>(post_init_ticks - i - 1);
            if (ws->TryCompleteBootWaterSettle(m_registry, settle_anchors, phys, skipped))
                break;
        }
        // Consume the final regional write's render invalidations before resetting
        // its transient timeline. One additional streaming barrier, no water step.
        if (regional_boot) {
            co_yield Core::Steps::Pause{};
            update_world();
            co_await ws->SettleStreamingJobs();
        }
    }
    if (stop.stop_requested())
        co_return false;
    // Settle-exit summary: the heavy oracle asserts the settle CONTRACT —
    // fresh boots initialize participating water; loaded boots skip the settle
    // (water paused, state preserved). awake > 0 is EXPECTED (the network flows
    // perpetually); reproducibility comes from the pause + persisted cursor.
    {
        std::size_t water_chunks = 0, awake = 0, crest_pending = 0;
        const auto chunks = water_snapshot();
        const std::size_t uninited = count_uninited(chunks, crest_pending);
        for (const auto& c : chunks) {
            if (c && c->has_water_sim.load(std::memory_order_acquire)) {
                ++water_chunks;
                if (!c->is_water_sleeping.load(std::memory_order_relaxed))
                    ++awake;
            }
        }
        LUMINUMBRA_CORE_INFO(
            "Boot water settle exit: {} water-inited ({} awake), {} NOT water-inited, {} "
            "crest-only columns not yet inited, {} chunks total, {} settle passes{}",
            water_chunks,
            awake,
            uninited,
            crest_pending,
            chunks.size(),
            settle_iters,
            water_loaded_from_save ? " [loaded: water settle skipped, state preserved]" : "");
        stats.water_chunks = water_chunks;
        stats.awake = awake;
        stats.uninited = uninited;
        stats.iterations = settle_iters;
        stats.water_settle_skipped = water_loaded_from_save;
        stats.legacy_water_cells_stepped = legacy_water_cells_stepped;
    }
    co_return !regional_boot || water_loaded_from_save ||
        (stats.water_chunks > 0 && stats.uninited == 0);
}

struct GameSession::LoadedWorldState {
    WorldStreamingState chunks;
    std::vector<IVec3> durable_inventory;
    WorldClock clock;
    std::uint64_t item_tick = 0;
    bool checkpoint = false;
    bool AdmitItems(const luminumbra::game::ItemCatalogue* items,
                    const SessionPlayers* players,
                    std::set<std::uint64_t>& identities,
                    std::string& error) const;
    std::shared_ptr<const Systems::WeatherSchedule> weather_schedule;
    std::unique_ptr<Systems::WeatherSystem> weather_system;
    std::uint64_t weather_schedule_tick = 0;
    Vec3 weather_schedule_anchor{};
    std::size_t water_sim_cursor = 0;
    // Tick the ambient fields of a regions-off save were advanced to; 0 when absent.
    std::uint64_t legacy_ambient_tick = 0;
    // Terrain mesher revision recorded by the loaded save; 0 when absent.
    std::uint32_t terrain_mesher_revision = 0;
    std::optional<Vec3> ambient_anchor;
    std::optional<WorldCalendar> render_calendar;
    std::optional<ActiveRegionLedger> ledger;
    GroundObjectStore ground_objects;
    std::optional<int> farming_seeds;
    luminumbra::simulation::OrderedEventBus::PreparedBatch pending;
    FieldPageState field_pages;
    bool snapshot_present = false;
    bool requires_index = false;
    Ecs::EntityRegistrySnapshot plants;
    luminumbra::ai::CreatureSnapshot creatures;
    Containers::ContainerSnapshot containers;
    SimulatedTraceField trace_field;
    ExploredAreaRecord explored_areas;
    DiscoveredPlaces discovered_places;
    std::vector<ComponentBlock> components;
    Persistence::DestructionRoster destructibles;
    Destruction::FractureLibrary fractures;
    std::shared_ptr<Persistence::OwnerContinuation> continuation;
    bool FinishBodyAdmission(const WorldPreparationOptions& options,
                             bool resetting_clock,
                             Vec3 spawn,
                             std::string& error);
    std::optional<body::RestoredBodies> body_owners;
    std::vector<BodyParticipant> body_participants;
    std::unique_ptr<Systems::PhysicsSystem> owner_physics;
    bool input_refused = false;
    std::optional<luminumbra::fields::EnergyFieldState> energy;
};

namespace {
// Queues the saved pending energy deposits. Refuses incompatible channels or an invalid deposit.
bool QueuePendingDeposits(const Persistence::SimulationPendingState& pending,
                          std::optional<luminumbra::fields::EnergyFieldState>& energy,
                          std::string& error) {
    if (pending.deposits.empty())
        return true;
    if (!energy || energy->channels() != pending.channels) {
        error = "Incompatible pending energy channels.";
        return false;
    }
    for (const auto& deposit : pending.deposits) {
        if (!energy->QueueRegionalDeposit(deposit.emitter_id,
                                          deposit.cx,
                                          deposit.cz,
                                          deposit.channel,
                                          static_cast<std::uint32_t>(deposit.amount))) {
            error = "Invalid pending energy deposit.";
            return false;
        }
    }
    return true;
}

// Adopts the frozen authority projection into a loaded ledger that still needs it.
template<class State>
bool AdoptFrozenProjection(State& state,
                           const fs::path& save_dir,
                           const std::stop_token& stop,
                           std::string& error) {
    if (!state.ledger || !state.ledger->needs_frozen_projection_adoption())
        return true;
    try {
        FrozenAuthority::Adopt(*state.ledger,
                               state.ground_objects,
                               state.field_pages,
                               state.energy ? &*state.energy : nullptr,
                               state.creatures,
                               save_dir,
                               state.requires_index,
                               state.chunks,
                               state.durable_inventory,
                               stop);
    } catch (const std::exception& failure) {
        error = std::string("Cannot adopt frozen authority: ") + failure.what();
        return false;
    }
    return true;
}

bool HasUnboundCreatureControllers(const entt::registry& registry) {
    const auto unbound = registry.view<const Components::CreaturePhysicsComponent>(
        entt::exclude<Components::CreatureRegionComponent>);
    return unbound.begin() != unbound.end();
}

bool AdmitSessionCreatures(const luminumbra::ai::CreatureSnapshot& roster,
                           const luminumbra::ai::DistantPolicy* policy,
                           ActiveRegionLedger* ledger,
                           std::string& error) {
    if (ledger &&
        (!ledger->creature_content().empty() || !roster.entities.empty() ||
         (policy && policy->Authored())) &&
        (!policy || !ledger->bind_creature_content(policy->Identity()))) {
        error = "Saved distant policy, species or population identity mismatch.";
        return false;
    }
    // Every saved animal is admitted against the species and region limits. The square limit
    // only stops new animals, so a roster over it, written before the limit existed or opened
    // under a tighter one, still opens; the animals leave an over-full square as they move.
    luminumbra::ai::DistantPopulation counts;
    for (const auto& record : roster.entities) {
        try {
            const auto& components = record.components;
            const auto id =
                components.at("Creature").at("data").at("species_id").get<std::uint16_t>();
            const auto& owner = components.at("Region").at("data");
            const auto place = luminumbra::ai::CreatureRecordPlaceOf(record);
            if (!policy || !policy->TryAddExisting(counts,
                                                   id,
                                                   owner.at("owner_x").get<std::int32_t>(),
                                                   owner.at("owner_z").get<std::int32_t>(),
                                                   place.square,
                                                   place.predator,
                                                   place.living)) {
                error = "Distant policy refused creature species or population limit.";
                return false;
            }
        } catch (const std::exception& failure) {
            error = "Saved creature " + std::to_string(record.id) +
                    " cannot be placed: " + failure.what();
            return false;
        }
    }
    return true;
}

std::unique_ptr<Systems::WeatherSystem> PrepareWeatherSystem(
    int seed, const std::shared_ptr<const Systems::WeatherSchedule>& schedule, std::string& error) {
    auto weather = std::make_unique<Systems::WeatherSystem>(seed);
    if (schedule && !weather->SetSchedule(*schedule)) {
        error = "Weather schedule installation refused: invalid schedule or setup already locked.";
        LUMINUMBRA_CORE_ERROR("World open refused: {}", error);
        return nullptr;
    }
    // The session owns the schedule identity; nothing installs one after setup.
    weather->LockSchedule();
    return weather;
}

bool FoliageOwnsRegion(const FoliageFieldPages& channel, RegionKey owner) {
    if (owner.x < -32768 || owner.x > 32767 || owner.z < -32768 || owner.z > 32767) {
        return false;
    }
    const auto x = owner.x * 32, z = owner.z * 32;
    // A 512 m owner contains 32 page columns. Probe each column once, so a
    // missing owner never scans dormant pages elsewhere in the same X stripe.
    for (int offset = 0; offset < 32; ++offset) {
        const auto found = channel.pages().lower_bound({x + offset, z});
        if (found != channel.pages().end() && found->first.x == x + offset &&
            found->first.z < z + 32) {
            return true;
        }
    }
    return false;
}
std::uint64_t FoliageInputPriorTick(const ActiveRegionRecord& record,
                                    std::optional<std::uint64_t> completion) {
    const auto prior = luminumbra::foliage::FoliagePriorTick(record, completion);
    return record.frozen_at == 0 ? std::max(prior, record.first_active) : prior;
}
bool FoliageHistoryExpired(const ActiveRegionRecord& record,
                           std::optional<std::uint64_t> completion,
                           std::uint64_t tick) {
    const auto prior = FoliageInputPriorTick(record, completion);
    return record.state != RegionState::Frozen && prior <= tick &&
           tick - prior >= luminumbra::foliage::FoliageWindowReplay::kStepBudget;
}
std::optional<RegionKey> FoliageOwner(const Components::PlantRegionComponent* owner,
                                      const Components::TransformComponent* transform) {
    if (owner) {
        return RegionKey{owner->owner_x, owner->owner_z};
    }
    if (transform && ActiveRegionLedger::valid_anchor(transform->position)) {
        return ActiveRegionLedger::region_at(transform->position);
    }
    return {};
}
std::optional<RegionKey> PlantHistoryOwner(const entt::registry& registry, entt::entity entity) {
    return FoliageOwner(registry.try_get<Components::PlantRegionComponent>(entity),
                        registry.try_get<Components::TransformComponent>(entity));
}

// Runtime-only owner membership. Signals queue topology/ownership changes; mutable
// payloads are read when selecting. Membership is bounded by EnTT's entity mask;
// the queue records changed components only, never a per-tick roster copy.
class FoliageParticipants {
public:
    explicit FoliageParticipants(entt::registry& original, bool secondary)
        : m_original(original)
        , m_secondary(secondary) {
        luminumbra::foliage::stage_detail::Participants(
            [&]<typename T> {
                for (const auto entity : original.view<const T>()) {
                    ++m_visits;
                    Changed(original, entity);
                }
            },
            m_secondary);
        try {
            Tracked([&]<typename T> {
                original.on_construct<T>().template connect<&FoliageParticipants::Changed>(*this);
                original.on_update<T>().template connect<&FoliageParticipants::Changed>(*this);
                original.on_destroy<T>().template connect<&FoliageParticipants::Changed>(*this);
            });
        } catch (...) {
            Disconnect();
            throw;
        }
    }
    ~FoliageParticipants() {
        Disconnect();
    }
    FoliageParticipants(const FoliageParticipants&) = delete;
    FoliageParticipants& operator=(const FoliageParticipants&) = delete;
    FoliageParticipants(FoliageParticipants&&) = delete;
    FoliageParticipants& operator=(FoliageParticipants&&) = delete;

    void Compare(const FoliageParticipants& other, const auto& check) const {
        check(m_members == other.m_members, "participants.members");
        check(m_owners == other.m_owners, "participants.owners");
        check(m_plantCounts == other.m_plantCounts, "participants.plant_counts");
        check(m_plantPhases == other.m_plantPhases, "participants.plant_phases");
        check(m_candidates == other.m_candidates, "participants.candidates");
        check(m_selectedOwners == other.m_selectedOwners, "participants.selected_owners");
    }
    std::uint64_t member_changes() const {
        return m_memberChanges;
    }
    void Changed(entt::registry&, entt::entity entity) {
        auto& slot = ChangeSlot(entity);
        if (slot == kAbsent) {
            m_changes.push_back(entity);
            slot = m_changes.size() - 1;
        } else {
            // Retain the newest generation, even across many idle-tick births.
            m_changes[slot] = entity;
        }
    }
    // At most one queued entry per entity slot, including recycled handles.
    // Reserve only the actual birth slots before the no-throw commit, including
    // sparse handles beyond an unrelated roster. No whole-index expansion.
    void ReservePublication(std::span<const entt::entity> births) {
        const auto count = births.size();
        const auto limit = m_changes.max_size();
        if (count > limit - m_selected || count + m_selected > limit - m_changes.size()) {
            throw std::length_error("Foliage change queue too large");
        }
        for (const auto entity : births) {
            ChangeSlot(entity);
        }
        m_changes.reserve(std::min(kSlotCount, m_changes.size() + count + m_selected));
    }
    // Keep first/last plant changes until publication, even if preflight has
    // already drained the change queue and the actual windows differ.
    void ApplyChanges(const GameSession& session, bool idle) {
        for (const auto entity : m_changes) {
            if (idle) {
                ChangeSlot(entity) = kAbsent;
            }
            ++m_visits;
            const auto index = static_cast<std::size_t>(entt::to_entity(entity));
            const auto old = m_members.find(index);
            const auto member = Resolve(entity, session);
            if (old != m_members.end() && member && old->second == *member) {
                continue;
            }
            if (old != m_members.end()) {
                const auto& prior = old->second;
                if (prior.plant && prior.owner) {
                    auto& count = m_plantCounts.at(*prior.owner);
                    if (--count == 0) {
                        m_plantCounts.erase(*prior.owner);
                        m_publicationPlants.try_emplace(*prior.owner);
                    }
                }
                m_candidates.erase(prior.entity);
                auto& bucket = m_owners.at(prior.owner);
                bucket.erase(prior.entity);
                if (bucket.empty()) {
                    m_owners.erase(prior.owner);
                }
                if (prior.phase) {
                    auto& phase = m_plantPhases.at(*prior.phase);
                    phase.erase(prior.entity);
                    if (phase.empty()) {
                        m_plantPhases.erase(*prior.phase);
                    }
                }
                m_members.erase(old);
                ++m_memberChanges;
            }
            if (member) {
                m_members.emplace(index, *member);
                m_owners[member->owner].insert(entity);
                if (member->plant && member->owner) {
                    auto& count = m_plantCounts[*member->owner];
                    if (++count == 1) {
                        m_publicationPlants.try_emplace(*member->owner);
                    }
                }
                if (member->phase) {
                    m_plantPhases[*member->phase].insert(entity);
                }
                if (m_selectedOwners.contains(member->owner)) {
                    m_candidates.insert(entity);
                }
                ++m_memberChanges;
            }
        }
        if (idle) {
            m_changes.clear();
            m_selectedOwners.clear();
            m_candidates.clear();
        }
        RestorePlantCounts();
    }
    // A discarded selection may be followed by a different preflight.
    // Keep the affected keys, but restore every count from the live roster.
    void RestorePlantCounts() {
        for (auto& [key, count] : m_publicationPlants) {
            count = PlantCount(key);
        }
    }
    void AddStagedPlants(const entt::registry& staged, std::uint64_t& visits) {
        for (const auto entity : staged.view<const Components::PlantTag>()) {
            ++visits;
            if (const auto owner = PlantHistoryOwner(staged, entity)) {
                ++PublicationCount(*owner);
            }
        }
    }
    const auto& PublicationPlants() const {
        return m_publicationPlants;
    }
    bool HasSurvivingPlants(RegionKey key) const {
        const auto found = m_publicationPlants.find(key);
        return found == m_publicationPlants.end() ? PlantCount(key) != 0 : found->second != 0;
    }
    void Published() noexcept {
        m_publicationPlants.clear();
    }
    bool HasChanges() const {
        return !m_changes.empty();
    }
    entt::registry Select(const luminumbra::foliage::RegionalFoliageWindows& windows,
                          const luminumbra::ai::CreatureTickAdmission* admission,
                          const GameSession& session,
                          const WorldClock& clock,
                          RegionConsumerGate::PlantWindows& plants,
                          bool same_owners,
                          bool reference) {
        auto plant_window = plants.begin();
        const auto* policy = session.GetDistantPolicy();
        namespace Comp = Luminumbra::Components;
        std::vector<entt::entity> extras;
        const auto add_extra = [&](entt::entity entity) {
            if (m_candidates.insert(entity).second) {
                extras.push_back(entity);
            }
        };
        if (!same_owners) {
            SelectOwners(windows);
        }
        for (const auto entity : m_changes) {
            ChangeSlot(entity) = kAbsent;
            // Admission precedes movement, so a mover may have left a due owner.
            if (admission && m_original.valid(entity) &&
                m_original.all_of<Comp::CreatureComponent>(entity) && admission->Allows(entity)) {
                add_extra(entity);
            }
        }
        m_changes.clear();
        // Active and region-due plants already participate above. Only visit
        // the eight possible faster species phases, never the dormant roster.
        if (!m_plantPhases.empty()) {
            for (std::uint8_t shift = 1; shift <= 8; ++shift) {
                const auto phase =
                    static_cast<std::uint32_t>(clock.tick() & ((std::uint64_t{1} << shift) - 1));
                const auto found = m_plantPhases.find({shift, phase});
                if (found != m_plantPhases.end()) {
                    for (const auto entity : found->second) {
                        add_extra(entity);
                    }
                }
            }
        }
        if (reference) {
            RebuildAndCheck(session, windows, clock, admission, extras);
        }
        std::vector<entt::entity> ordered;
        ordered.reserve(m_candidates.size());
        for (const auto entity : m_candidates) {
            ++m_visits;
            const auto* owner = m_original.try_get<const Comp::PlantRegionComponent>(entity);
            const auto* transform = m_original.try_get<const Comp::TransformComponent>(entity);
            const auto region = FoliageOwner(owner, transform);
            bool include = !owner && !transform && !windows.elapsed.empty();
            if (region) {
                const auto found = windows.elapsed.find(*region);
                include = found != windows.elapsed.end() && (owner || found->second != 0);
            }
            if (owner && policy && policy->HasPlantRules()) {
                const auto* growth = m_original.try_get<Comp::PlantGrowthComponent>(entity);
                if (const auto* rules = growth ? policy->FindPlant(growth->species_id) : nullptr) {
                    const RegionKey key{owner->owner_x, owner->owner_z};
                    const auto& records = session.GetActiveRegionLedger().records();
                    const auto found = records.find(key);
                    const auto window =
                        found == records.end()
                            ? std::nullopt
                            : luminumbra::foliage::PlantPolicyWindow(
                                  found->second, key, *rules, clock, owner->region_stamp);
                    include = window.has_value();
                    if (window) {
                        while (plant_window != plants.end() && plant_window->first < entity) {
                            plant_window = plants.erase(plant_window);
                        }
                        if (plant_window != plants.end() && plant_window->first == entity) {
                            plant_window->second = *window;
                            ++plant_window;
                        } else {
                            plants.emplace_hint(plant_window, entity, *window);
                        }
                    }
                }
            }
            if (admission && m_original.all_of<Comp::CreatureComponent>(entity)) {
                include = admission->Allows(entity);
            }
            if (include) {
                ordered.push_back(entity);
                // Replace only the selected part of each owner's live roster.
                // AddStagedPlants will restore survivors and count births.
                if (!reference && region && m_original.all_of<Comp::PlantTag>(entity)) {
                    --PublicationCount(*region);
                }
            }
        }
        plants.erase(plant_window, plants.end());
        for (const auto entity : extras) {
            m_candidates.erase(entity);
        }
        auto selected = luminumbra::foliage::stage_detail::CopySelectedFoliage(
            m_original, ordered, m_secondary);
        for (const auto entity : ordered) {
            ++m_visits;
            if (m_original.all_of<Comp::CreatureComponent>(entity)) {
                Changed(m_original, entity);
            }
        }
        m_selected = ordered.size();
        return selected;
    }
    [[nodiscard]] std::uint64_t visits() const {
        return m_visits;
    }

private:
    // Reconstruct from the live component pools, without using the signal queue
    // or the retained owner buckets. Check before replacing the selection so
    // a missed notification cannot be silently repaired by the reference pass.
    void RebuildAndCheck(const GameSession& session,
                         const luminumbra::foliage::RegionalFoliageWindows& windows,
                         const WorldClock& clock,
                         const luminumbra::ai::CreatureTickAdmission* admission,
                         std::vector<entt::entity>& extras) {
        const auto retained = std::exchange(m_candidates, {});
        const auto members = std::exchange(m_members, {});
        const auto counts = std::exchange(m_plantCounts, {});
        m_owners.clear();
        m_plantPhases.clear();
        m_selectedOwners.clear();
        extras.clear();
        if (!windows.elapsed.empty()) {
            m_selectedOwners.insert(std::nullopt);
        }
        for (const auto& [key, elapsed] : windows.elapsed) {
            m_selectedOwners.insert(key);
        }
        luminumbra::foliage::stage_detail::Participants(
            [&]<typename T> {
                for (const auto entity : m_original.view<const T>()) {
                    const auto index = static_cast<std::size_t>(entt::to_entity(entity));
                    if (m_members.contains(index)) {
                        continue;
                    }
                    const auto member = Resolve(entity, session);
                    if (!member) {
                        // An admitted mover can lack a valid post-move anchor.
                        if constexpr (std::is_same_v<T, Components::CreatureComponent>) {
                            if (admission && admission->Allows(entity)) {
                                m_candidates.insert(entity);
                                extras.push_back(entity);
                            }
                        }
                        continue;
                    }
                    m_members.emplace(index, *member);
                    m_owners[member->owner].insert(entity);
                    if (member->plant && member->owner) {
                        ++m_plantCounts[*member->owner];
                    }
                    const bool creature = m_original.all_of<Components::CreatureComponent>(entity);
                    bool extra = creature && admission && admission->Allows(entity);
                    if (member->phase) {
                        m_plantPhases[*member->phase].insert(entity);
                        const auto [shift, phase] = *member->phase;
                        const auto mask = (std::uint64_t{1} << shift) - 1;
                        extra = extra || (clock.tick() & mask) == phase;
                    }
                    if (m_selectedOwners.contains(member->owner)) {
                        m_candidates.insert(entity);
                    } else if (extra) {
                        m_candidates.insert(entity);
                        extras.push_back(entity);
                    }
                }
            },
            m_secondary);
        if (retained != m_candidates || members != m_members || counts != m_plantCounts) {
            throw std::logic_error("Foliage ownership changed without a registry notification");
        }
    }
    void SelectOwners(const luminumbra::foliage::RegionalFoliageWindows& windows) {
        // Keep the union in handle order. Only owners entering or leaving this
        // schedule need their buckets visited. Unowned opt-ins follow any due key.
        std::erase_if(m_selectedOwners, [&](const auto& key) {
            if (key ? windows.elapsed.contains(*key) : !windows.elapsed.empty()) {
                return false;
            }
            if (const auto found = m_owners.find(key); found != m_owners.end()) {
                for (const auto entity : found->second) {
                    m_candidates.erase(entity);
                }
            }
            return true;
        });
        const auto add_owner = [&](std::optional<RegionKey> key) {
            if (m_selectedOwners.insert(key).second) {
                if (const auto found = m_owners.find(key); found != m_owners.end()) {
                    m_candidates.insert(found->second.begin(), found->second.end());
                }
            }
        };
        for (const auto& [key, elapsed] : windows.elapsed) {
            add_owner(key);
        }
        if (!windows.elapsed.empty()) {
            add_owner(std::nullopt);
        }
    }
    void Disconnect() {
        Tracked([&]<typename T> {
            if (std::as_const(m_original).storage<T>()) {
                m_original.on_construct<T>().template disconnect<&FoliageParticipants::Changed>(
                    *this);
                m_original.on_update<T>().template disconnect<&FoliageParticipants::Changed>(*this);
                m_original.on_destroy<T>().template disconnect<&FoliageParticipants::Changed>(
                    *this);
            }
        });
    }
    template<typename Function>
    void Tracked(const Function& function) {
        luminumbra::foliage::stage_detail::Participants(function, m_secondary);
        function.template operator()<Components::TransformComponent>();
        function.template operator()<Components::PlantRegionComponent>();
        function.template operator()<Components::PlantGrowthComponent>();
    }
    using Phase = std::pair<std::uint8_t, std::uint32_t>;
    std::map<Phase, std::set<entt::entity>> m_plantPhases;
    std::map<RegionKey, std::size_t> m_plantCounts;
    std::map<RegionKey, std::size_t> m_publicationPlants;
    std::size_t PlantCount(RegionKey key) const {
        const auto found = m_plantCounts.find(key);
        return found == m_plantCounts.end() ? 0 : found->second;
    }
    std::size_t& PublicationCount(RegionKey key) {
        const auto [found, inserted] = m_publicationPlants.try_emplace(key);
        if (inserted) {
            found->second = PlantCount(key);
        }
        return found->second;
    }
    struct Member {
        entt::entity entity;
        std::optional<RegionKey> owner;
        std::optional<Phase> phase;
        bool plant = false;
        bool operator==(const Member&) const = default;
    };
    std::optional<Member> Resolve(entt::entity entity, const GameSession& session) const {
        namespace Comp = Luminumbra::Components;
        if (!m_original.valid(entity)) {
            return {};
        }
        bool participant = false;
        luminumbra::foliage::stage_detail::Participants(
            [&]<typename T> { participant = participant || m_original.all_of<T>(entity); },
            m_secondary);
        if (!participant) {
            return {};
        }
        const auto* owner = m_original.try_get<const Comp::PlantRegionComponent>(entity);
        const auto* transform = m_original.try_get<const Comp::TransformComponent>(entity);
        const auto region = FoliageOwner(owner, transform);
        if (transform && !region) {
            return {};
        }
        Member result{entity, region, {}, m_original.all_of<Comp::PlantTag>(entity)};
        if (owner && region) {
            const auto* policy = session.GetDistantPolicy();
            const auto* growth = m_original.try_get<const Comp::PlantGrowthComponent>(entity);
            if (const auto* rules =
                    policy && growth ? policy->FindPlant(growth->species_id) : nullptr) {
                const auto shift = rules->max_cadence_shift;
                result.phase = Phase{shift, ActiveRegionLedger::phase(*region, shift)};
            }
        }
        return result;
    }
    std::set<std::optional<RegionKey>> m_selectedOwners;
    std::set<entt::entity> m_candidates;
    std::uint64_t m_memberChanges = 0;
    static constexpr auto kAbsent = std::numeric_limits<std::size_t>::max();
    static constexpr std::size_t kSlotCount =
        static_cast<std::size_t>(entt::entt_traits<entt::entity>::entity_mask) + 1;
    static constexpr std::size_t kSlotPageSize = 1024;
    using SlotPage = std::array<std::size_t, kSlotPageSize>;
    std::size_t& ChangeSlot(entt::entity entity) {
        const auto index = static_cast<std::size_t>(entt::to_entity(entity));
        auto& page = m_slots[index / kSlotPageSize];
        if (!page) {
            auto prepared = std::make_unique<SlotPage>();
            prepared->fill(kAbsent);
            page = std::move(prepared);
        }
        return (*page)[index % kSlotPageSize];
    }
    entt::registry& m_original;
    bool m_secondary = false;
    std::map<std::optional<RegionKey>, std::set<entt::entity>> m_owners;
    std::map<std::size_t, Member> m_members;
    // At most entity_mask + 1 slots/changes, independent of elapsed ticks.
    // Slot payloads allocate only for changed handles, in 1024-entry pages.
    std::array<std::unique_ptr<SlotPage>, (kSlotCount - 1) / kSlotPageSize + 1> m_slots{};
    std::vector<entt::entity> m_changes;
    std::size_t m_selected = 0;
    std::uint64_t m_visits = 0;
};

// The first diagnostic a failed read reported, or the fallback when it gave none.
std::string FirstErrorOr(const std::vector<std::string>& errors, std::string_view fallback) {
    return errors.empty() ? std::string(fallback) : errors.front();
}
} // namespace

bool GameSession::CreatureIsDead(entt::entity entity) const {
    return luminumbra::ai::DecompIsDead(m_registry, entity);
}

struct GameSession::FoliageStep {
    explicit FoliageStep(entt::registry& original, bool elapsed)
        : participants(original, elapsed) {}
    FoliageParticipants participants;
    luminumbra::foliage::FoliageRegistryStage registry;
    luminumbra::foliage::RegionalFoliageWindows windows;
    RegionConsumerGate::PlantWindows plant_windows;
    FieldPageState pages, changes;
    using Interior = luminumbra::foliage::FoliageInteriorReplay;
    Interior::Owners interiors;
    std::set<RegionKey> staged_owners;
    std::uint64_t soil_revision = 0, irrigation_revision = 0;
    std::optional<std::uint64_t> border_revision;
    std::vector<RegionKey> border_sources, border_scratch;
    bool committed = false;
    FoliageIndexWork index_work;
    std::vector<std::int32_t> border_fluxes;
    std::map<RegionKey, std::uint32_t> field_windows;
    luminumbra::foliage::FoliageEdges borders;
    // Owner indexes are capped by kMaxRegions and pruned using retention deltas.
    std::map<RegionKey, std::uint64_t> last_ticks, committed_ticks;
    std::set<RegionKey> pending, field_owners;
    std::map<std::uint8_t, std::set<RegionKey>> border_owners;
    std::uint64_t published_tick = 0;
    std::unique_ptr<luminumbra::foliage::FoliageWindowReplay> replay;
    std::map<RegionKey, std::uint64_t> replay_work;
    std::map<std::uint8_t, std::map<std::uint32_t, std::set<RegionKey>>> cadence_owners;
    std::map<RegionKey, std::pair<std::uint8_t, std::uint32_t>> cadences;
    std::vector<RegionKey> storm_handover_owners;
    std::set<RegionKey> deferred;
    entt::registry idle_registry;
    std::map<RegionKey, std::pair<RegionState, std::pair<std::uint8_t, std::uint32_t>>> states;
    bool has_registry_work = false;
    std::uint64_t target_tick = 0, replay_cell_visits = 0;
    std::uint32_t advanced_steps = 0;
    std::uint64_t staged_pages = 0, preparation_pages = 0;
    bool active = false, blocked = false, prepared = false, advanced = false;
    // Runtime-only fence for scheduled work that has not reached live foliage.
    bool incomplete = false;
    // One entry per retained history owner, either scheduled or stale. The
    // publication index owns prepared nodes until the no-throw transfer.
    class Deadlines {
        std::map<std::uint64_t, std::set<RegionKey>> by_tick;
        std::map<RegionKey, std::uint64_t> by_owner;
        std::set<RegionKey> stale;

    public:
        bool operator==(const Deadlines&) const = default;
        void Bind(GameSession& session, bool waiting) const {
            auto& gate = session.m_registry.ctx().get<luminumbra::foliage::FarmingReplayGate>();
            gate.blocked = session.m_regionFault || waiting || !stale.empty();
            gate.current_deadline =
                session.m_worldClock.tick() + luminumbra::foliage::FoliageWindowReplay::kStepBudget;
            // Even a single unreplayed tick must seal its historical sources.
            const bool has_gap = !by_tick.empty() && by_tick.begin()->first < gate.current_deadline;
            gate.inputs_pending = waiting || !stale.empty() || has_gap;
            gate.owner_deadlines = &by_owner;
            gate.owner_ledger = &session.m_activeRegionLedger;
        }
        void Remove(RegionKey key) {
            const auto found = by_owner.find(key);
            if (found != by_owner.end()) {
                auto& owners = by_tick.at(found->second);
                owners.erase(key);
                if (owners.empty()) {
                    by_tick.erase(found->second);
                }
                by_owner.erase(found);
            }
            stale.erase(key);
        }
        void Include(RegionKey key,
                     const ActiveRegionLedger& ledger,
                     std::uint64_t tick,
                     bool advancing) {
            const auto found = ledger.records().find(key);
            if (found == ledger.records().end() || found->second.state == RegionState::Frozen) {
                return;
            }
            const auto prior =
                advancing ? tick
                          : FoliageInputPriorTick(found->second, ledger.foliage_completion(key));
            const auto deadline = prior + luminumbra::foliage::FoliageWindowReplay::kStepBudget;
            if (deadline <= tick) {
                stale.insert(key);
            } else if (by_owner.emplace(key, deadline).second) {
                by_tick[deadline].insert(key);
            }
        }
        bool Expired(std::uint64_t tick) const {
            return !stale.empty() || (!by_tick.empty() && by_tick.begin()->first <= tick);
        }
        void Expire(std::uint64_t tick) {
            // Each deadline is removed once. Idle owners are never polled.
            while (!by_tick.empty() && by_tick.begin()->first <= tick) {
                for (const auto key : by_tick.begin()->second) {
                    stale.insert(key);
                    by_owner.erase(key);
                }
                by_tick.erase(by_tick.begin());
            }
        }
        void Merge(Deadlines& prepared_nodes) noexcept {
            stale.merge(prepared_nodes.stale);
            by_owner.merge(prepared_nodes.by_owner);
            for (auto& [deadline, owners] : prepared_nodes.by_tick) {
                const auto found = by_tick.find(deadline);
                if (found != by_tick.end()) {
                    found->second.merge(owners);
                }
            }
            by_tick.merge(prepared_nodes.by_tick);
            prepared_nodes.by_tick.clear();
        }
    };
    Deadlines deadlines, publication_deadlines;
    std::uint64_t persistence_owner_visits = 0;

    void UpdateFarmingGate(GameSession& session) const {
        deadlines.Bind(session, blocked);
    }
    static bool IndexedPersistencePending(const GameSession& session) {
        const auto* step = session.m_foliageStep.get();
        // Rollback proves stamp ownership, not load admission. A fault can
        // precede deadline expiration on the very tick that history expires.
        return step && (step->incomplete || step->deadlines.Expired(session.m_worldClock.tick()) ||
                        (!session.m_regionFault && (step->blocked || step->prepared)));
    }
    static bool PersistencePending(const GameSession& session) {
        if (!session.m_activeRegionsEnabled) {
            return false;
        }
        const auto* step = session.m_foliageStep.get();
        if ((step && step->incomplete) ||
            (!session.m_regionFault && IndexedPersistencePending(session))) {
            return true;
        }
        // Save boundaries only: a fault can precede indexing a thaw, and
        // plants can be created between ticks. Check exactly the persisted
        // field/plant owners against the loader's rule before any save effects.
        // At most two kMaxPages channels and entity_mask + 1 plant handles.
        const auto expired = [&](RegionKey key) {
            const auto& records = session.m_activeRegionLedger.records();
            const auto found = records.find(key);
            return found != records.end() &&
                   FoliageHistoryExpired(found->second,
                                         session.m_activeRegionLedger.foliage_completion(key),
                                         session.m_worldClock.tick());
        };
        for (const bool soil : {true, false}) {
            const auto& channel =
                soil ? session.m_fieldPages.soil() : session.m_fieldPages.irrigation();
            for (const auto& [key, page] : channel.pages()) {
                if (expired(FieldPageState::region_of_scent_cell({key.x * 16, key.z * 16}))) {
                    return true;
                }
            }
        }
        for (const auto entity : session.m_registry.view<const Components::PlantTag,
                                                         const Components::PlantGrowthComponent,
                                                         const Components::PlantGenomeComponent,
                                                         const Components::TransformComponent>()) {
            const auto owner = PlantHistoryOwner(session.m_registry, entity);
            if (owner && expired(*owner)) {
                return true;
            }
        }
        return false;
    }
    static bool LoadPending(const GameSession& session) {
        // A validated replacement can recover even an unrestorable fault.
        // Async adoption can be polled each frame; consult only the O(1) index.
        return !session.m_regionFault && IndexedPersistencePending(session);
    }

    void IndexOwner(RegionKey key, const ActiveRegionRecord& record) {
        if (record.state != RegionState::Frozen) {
            cadence_owners[record.cadence_shift][record.cadence_phase].insert(key);
            cadences[key] = {record.cadence_shift, record.cadence_phase};
        }
    }
    void IndexNewOwner(RegionKey key, const ActiveRegionLedger& ledger) {
        if (!cadences.contains(key)) {
            const auto found = ledger.records().find(key);
            if (found != ledger.records().end()) {
                IndexOwner(key, found->second);
            }
        }
    }
    void RemoveCadence(RegionKey key) {
        const auto found = cadences.find(key);
        if (found != cadences.end()) {
            const auto [shift, phase] = found->second;
            auto& phases = cadence_owners.at(shift);
            auto& owners = phases.at(phase);
            owners.erase(key);
            if (owners.empty()) {
                phases.erase(phase);
            }
            if (phases.empty()) {
                cadence_owners.erase(shift);
            }
            cadences.erase(found);
        }
    }
    void EraseOwner(RegionKey key) {
        interiors.erase(key);
        field_windows.erase(key);
        if (staged_owners.erase(key) != 0) {
            pages.discard_foliage_owner(key);
        }
        last_ticks.erase(key);
        committed_ticks.erase(key);
        pending.erase(key);
        deferred.erase(key);
        field_owners.erase(key);
        for (auto& [shift, owners] : border_owners) {
            owners.erase(key);
        }
        RemoveCadence(key);
        deadlines.Remove(key);
    }
    void RebuildFieldOwners(const GameSession& session) {
        field_owners.clear();
        border_owners.clear();
        // Persisted initialized cells are the participation record, including
        // sparse pages whose admitting plant or source has since disappeared.
        for (const bool soil : {true, false}) {
            const auto& channel =
                soil ? session.m_fieldPages.soil() : session.m_fieldPages.irrigation();
            for (const auto& [key, page] : channel.pages()) {
                const auto owner = FieldPageState::region_of_scent_cell({key.x * 16, key.z * 16});
                const auto found = session.m_activeRegionLedger.records().find(owner);
                if (found == session.m_activeRegionLedger.records().end()) {
                    continue;
                }
                const auto& record = found->second;
                field_owners.insert(owner);
                if (!soil && record.state != RegionState::Frozen) {
                    border_owners[record.cadence_shift].insert(owner);
                }
            }
        }
    }
    // The differential session derives both directions from current authority.
    // In particular, an eviction need not appear in a transition list.
    void RebuildReferenceSchedule(const ActiveRegionLedger& ledger) {
        cadences.clear();
        cadence_owners.clear();
        pending.clear();
        for (const auto& [key, record] : ledger.records()) {
            if (record.state == RegionState::Frozen) {
                continue;
            }
            cadences.emplace(key, std::pair{record.cadence_shift, record.cadence_phase});
            cadence_owners[record.cadence_shift][record.cadence_phase].insert(key);
            if (record.frozen_at != 0) {
                pending.insert(key);
            }
        }
    }
    // Cold start and the full-rebuild oracle read only published pages and
    // plants. Other participants can be selected without owning any history.
    void RebuildPublishedDeadlines(const GameSession& session) {
        deadlines = {};
        const auto include = [&](RegionKey key) {
            deadlines.Include(
                key, session.m_activeRegionLedger, session.m_worldClock.tick(), false);
        };
        for (const auto* channel :
             {&session.m_fieldPages.soil(), &session.m_fieldPages.irrigation()}) {
            for (const auto& [page, data] : channel->pages()) {
                include(FieldPageState::region_of_scent_cell({page.x * 16, page.z * 16}));
            }
        }
        const auto& published = session.m_registry;
        for (const auto entity : published.view<const Components::PlantTag>()) {
            if (const auto owner = PlantHistoryOwner(published, entity)) {
                include(*owner);
            }
        }
    }
    static void Initialize(GameSession& session) {
        if (!session.m_activeRegionsEnabled || session.m_foliageStep) {
            return;
        }
        auto candidate = std::make_unique<FoliageStep>(
            session.m_registry, session.m_authorityProfile.elapsed_consumers);
        auto& step = *candidate;
        for (const auto& [key, record] : session.m_activeRegionLedger.records()) {
            step.last_ticks.emplace(
                key,
                luminumbra::foliage::FoliagePriorTick(
                    record, session.m_activeRegionLedger.foliage_completion(key)));
            step.committed_ticks.emplace(key, record.last_ticked);
            if (!session.m_rebuildFoliageEachTick) {
                step.IndexOwner(key, record);
                if (record.frozen_at != 0 && record.state != RegionState::Frozen) {
                    step.pending.insert(key);
                }
            }
        }
        step.RebuildFieldOwners(session);
        if (session.m_rebuildFoliageEachTick) {
            step.RebuildReferenceSchedule(session.m_activeRegionLedger);
        }
        step.RebuildPublishedDeadlines(session);
        session.m_registry.ctx().emplace<luminumbra::foliage::FarmingReplayGate>();
        step.UpdateFarmingGate(session);
        session.m_foliageStep = std::move(candidate);
    }
    void StageOwner(const GameSession& session, RegionKey key) {
        if (!staged_owners.insert(key).second) {
            return;
        }
        if (!session.m_rebuildFoliageEachTick) {
            staged_pages += pages.capture_foliage_owner(session.m_fieldPages, key);
            return;
        }
        // Independent reference capture for differential tests, including sparse masks.
        for (const bool soil : {false, true}) {
            const auto& channel =
                soil ? session.m_fieldPages.soil() : session.m_fieldPages.irrigation();
            const luminumbra::foliage::FlatFoliageCells cells(channel, key);
            staged_pages += cells.prepared_pages();
            for (const auto& [cell, value] : cells) {
                if (!(soil ? pages.set_soil(cell, value) : pages.set_irrigation(cell, value))) {
                    throw std::runtime_error("Foliage staging refused");
                }
            }
        }
    }
    void ResetCandidate() {
        pages = {};
        staged_owners.clear();
        interiors.clear();
        field_windows.clear();
        border_revision.reset();
    }
    void AdmitPage(ScentCellKey cell, bool soil) {
        if (AdmitLivePage(cell, soil)) {
            auto& owner = interiors[FieldPageState::region_of_scent_cell(cell)];
            (soil ? owner.soil_ready : owner.moisture_ready) = false;
        }
    }
    void StartReplay() {
        replay = std::make_unique<luminumbra::foliage::FoliageWindowReplay>(
            pages, field_windows, target_tick, true, std::move(interiors));
        if (!plant_windows.empty()) {
            replay->BindPlants(plant_windows);
        }
    }
    void UpdateIndexes(GameSession& session, bool same_due) {
        const auto& records = session.m_activeRegionLedger.records();
        for (const auto key : session.m_regionSchedule.evicted) {
            EraseOwner(key);
        }
        for (const auto& transition : session.m_regionSchedule.transitions) {
            const auto found = records.find(transition.key);
            if (found == records.end()) {
                continue;
            }
            const auto& record = found->second;
            RemoveCadence(transition.key);
            IndexOwner(transition.key, record);
            if (record.frozen_at != 0 && record.state != RegionState::Frozen) {
                pending.insert(transition.key);
            } else if (record.state == RegionState::Frozen) {
                pending.erase(transition.key);
                deferred.erase(transition.key);
                deadlines.Remove(transition.key);
            }
            for (auto& [shift, owners] : border_owners) {
                owners.erase(transition.key);
            }
            if (record.state != RegionState::Frozen && field_owners.contains(transition.key) &&
                FoliageOwnsRegion(session.m_fieldPages.irrigation(), transition.key)) {
                border_owners[record.cadence_shift].insert(transition.key);
            }
        }
        if (same_due) {
            return;
        }
        std::erase_if(border_owners, [](const auto& bucket) { return bucket.second.empty(); });
        for (std::size_t index = 0; index < session.m_regionSchedule.due.size(); ++index) {
            const auto key = session.m_regionSchedule.due[index];
            // A new owner's committed stamp precedes scheduling, even when
            // Prepare is its first encounter with the runtime foliage index.
            committed_ticks.try_emplace(key, session.m_regionSchedule.prior_ticks[index]);
            IndexNewOwner(key, session.m_activeRegionLedger);
        }
    }
    void Begin(GameSession& session,
               bool preflight,
               const WorldClock& clock,
               const luminumbra::ai::CreatureTickAdmission* admission) {
        const auto& ledger = session.m_activeRegionLedger;
        auto& step = *this;
        // Guard even a partial preparation: every refusing allocation and
        // admission must abort and retain the incomplete-save refusal.
        prepared = true;
        target_tick = clock.tick();
        states.clear();
        staged_pages = preparation_pages = 0;
        // Only published pages and interiors can seed another transaction. An aborted
        // replay or a writer outside normal publication requires a fresh capture.
        const bool changed_outside_step =
            committed && (soil_revision != session.m_fieldPages.soil().revision() ||
                          irrigation_revision != session.m_fieldPages.irrigation().revision());
        if (!committed || changed_outside_step || session.m_rebuildFoliageEachTick) {
            RebuildFieldOwners(session);
            ResetCandidate();
        }
        committed = false;
        replay.reset();
        replay_work.clear();
        const bool needs_cursor = preflight || !ordinary || session.m_rebuildFoliageEachTick;
        std::erase_if(staged_owners, [&](RegionKey key) {
            if (windows.elapsed.contains(key)) {
                return false;
            }
            pages.discard_foliage_owner(key);
            field_windows.erase(key);
            return true;
        });
        const bool idle = step.windows.elapsed.empty() &&
                          (!session.m_distantPolicy || !session.m_distantPolicy->HasPlantRules());
        participants.ApplyChanges(session, idle);
        if (idle) {
            plant_windows.clear();
            if (session.m_rebuildFoliageEachTick) {
                // Also check ownership while all regions are between phases.
                // Only the reference session visits live pools on an idle tick.
                (void)participants.Select(
                    windows, nullptr, session, clock, plant_windows, false, true);
            }
            border_revision.reset();
            step.borders.clear();
            step.border_fluxes.clear();
            step.field_windows.clear();
            step.has_registry_work = false;
            if (needs_cursor) {
                StartReplay();
            }
            return;
        }
        // Reserve history for every scheduled owner, even while it is empty.
        // Window construction must see a missing first tick before insertion;
        // successful publication advances all entries without allocation.
        for (const auto& [key, elapsed] : step.windows.elapsed) {
            if (preflight || !step.last_ticks.contains(key)) {
                const auto& record = ledger.records().at(key);
                if (preflight) {
                    const auto cadence = std::pair{record.cadence_shift, record.cadence_phase};
                    states.emplace(key, std::pair{record.state, cadence});
                }
                step.last_ticks.try_emplace(
                    key,
                    luminumbra::foliage::FoliagePriorTick(record, ledger.foliage_completion(key)));
                step.committed_ticks.try_emplace(key, record.last_ticked);
            }
            if (step.field_owners.contains(key)) {
                step.StageOwner(session, key);
            }
        }
        DiscoverBorders(session.m_fieldPages, ledger.records());
        for (const auto& [cell, next] : step.borders) {
            for (const auto endpoint : {cell, next}) {
                const auto owner = FieldPageState::region_of_scent_cell(endpoint);
                step.StageOwner(session, owner);
                AdmitPage(endpoint, false);
                step.field_owners.insert(owner);
                step.border_owners[ledger.records().at(owner).cadence_shift].insert(owner);
            }
        }
        if (session.m_rebuildFoliageEachTick) {
            plant_windows.clear();
        }
        const bool reuse_selection = !preflight && same_schedule;
        auto selected = participants.Select(step.windows,
                                            admission,
                                            session,
                                            clock,
                                            plant_windows,
                                            reuse_selection,
                                            session.m_rebuildFoliageEachTick);
        // Admission is shared by every creation/load path through the sealed
        // registry selection. No live page is inserted before publication.
        const auto admit = [&](entt::entity entity, bool soil) {
            const auto plant = plant_windows.find(entity);
            if (plant != plant_windows.end() && !plant->second) {
                return;
            }
            const auto* transform = selected.try_get<const Components::TransformComponent>(entity);
            if (!transform || !ActiveRegionLedger::valid_anchor(transform->position)) {
                return;
            }
            const auto cell = luminumbra::foliage::FoliageCell(transform->position);
            const auto owner = FieldPageState::region_of_scent_cell(cell);
            const auto window = step.windows.elapsed.find(owner);
            if (window == step.windows.elapsed.end() || window->second == 0) {
                return;
            }
            step.StageOwner(session, owner);
            const auto& record = ledger.records().at(owner);
            AdmitPage(cell, soil);
            step.field_owners.insert(owner);
            if (!soil) {
                step.border_owners[record.cadence_shift].insert(owner);
            }
        };
        // Plant-only history follows the surviving publication roster below;
        // only activated pages leave a persistent field-owner entry.
        for (const auto entity : selected.view<const Components::PlantTag,
                                               const Components::SoilFeederComponent,
                                               const Components::PlantGrowthComponent>()) {
            admit(entity, true);
        }
        for (const auto entity : selected.view<const Components::WaterSourceComponent>()) {
            admit(entity, false);
        }
        // Retiring an owner removes its field window too. On the same one-tick
        // schedule only a newly staged owner can require an additional window.
        if (!reuse_selection || staged_owners.size() != field_windows.size()) {
            for (const auto& [key, elapsed] : step.windows.elapsed) {
                if (step.field_owners.contains(key)) {
                    // A fresh page has no historical field state to replay.
                    const bool fresh = elapsed > 1 &&
                                       !FoliageOwnsRegion(session.m_fieldPages.soil(), key) &&
                                       !FoliageOwnsRegion(session.m_fieldPages.irrigation(), key);
                    step.field_windows.insert_or_assign(key, fresh ? 1u : elapsed);
                }
            }
        }
        has_registry_work = luminumbra::foliage::FoliageRegistryStage::HasWork(
            selected, session.m_authorityProfile.elapsed_consumers);
        if (has_registry_work || !step.pages.empty() || !windows.resumes.empty()) {
            step.registry.Begin(selected, ledger, session.m_authorityProfile.elapsed_consumers);
        }
        if (needs_cursor) {
            StartReplay();
        }
    }
    // A successfully committed owner has exactly one elapsed tick if selected
    // again immediately. New, deferred and thawing owners need the ledger rules.
    std::vector<RegionKey> prior_schedule, due;
    std::vector<entt::entity> growth_entities;
    bool ordinary = false, same_schedule = false;
    void CaptureWindows(GameSession& session) {
        const auto& schedule = session.m_regionSchedule;
        const auto& ledger = session.m_activeRegionLedger;
        const auto& clock = session.m_worldClock;
        const bool consecutive = committed && !prepared && pending.empty() && deferred.empty() &&
                                 windows.resumes.empty() && target_tick + 1 == clock.tick() &&
                                 schedule.evicted.empty() && schedule.transitions.empty() &&
                                 !session.m_rebuildFoliageEachTick;
        same_schedule = consecutive && ordinary && prior_schedule == schedule.due;
        if (session.m_rebuildFoliageEachTick) {
            RebuildReferenceSchedule(ledger);
            // Retain only actual history. A first encounter must still look
            // absent to window construction, even after scheduling stamped it.
            const auto absent = [&](const auto& entry) {
                return !ledger.records().contains(entry.first);
            };
            std::erase_if(last_ticks, absent);
            std::erase_if(committed_ticks, absent);
            std::erase_if(deferred, [&](RegionKey key) { return !cadences.contains(key); });
            for (std::size_t index = 0; index < schedule.due.size(); ++index) {
                committed_ticks.try_emplace(schedule.due[index], schedule.prior_ticks[index]);
            }
        } else {
            UpdateIndexes(session, same_schedule);
        }
        if (same_schedule) {
            return;
        }
        border_revision.reset();
        prior_schedule = schedule.due;
        due = schedule.due;
        if (consecutive) {
            // Keep nodes for the intersection. Only entering owners need a new
            // elapsed calculation. Scheduling order need not be region-key order.
            std::sort(due.begin(), due.end());
            std::erase_if(windows.elapsed, [&](const auto& entry) {
                return !std::binary_search(due.begin(), due.end(), entry.first);
            });
            if (!ordinary) {
                // A previous reduced-cadence catch-up has already published its
                // final tick. Overlapping owners now have one live step again.
                for (auto& [key, elapsed] : windows.elapsed) {
                    elapsed = 1;
                }
                ordinary = true;
            }
            std::vector<RegionKey> entering;
            for (const auto key : due) {
                if (!windows.elapsed.contains(key)) {
                    entering.push_back(key);
                }
            }
            if (entering.empty()) {
                return;
            }
            auto added = luminumbra::foliage::BuildRegionalFoliageWindows(
                ledger, entering, last_ticks, pending, clock);
            index_work.windows += added.elapsed.size();
            windows.elapsed.merge(added.elapsed);
            windows.resumes.merge(added.resumes);
        } else {
            due.insert(due.end(), deferred.begin(), deferred.end());
            auto actual = luminumbra::foliage::BuildRegionalFoliageWindows(
                ledger, due, last_ticks, pending, clock);
            index_work.windows += actual.elapsed.size();
            if (prepared && (target_tick != clock.tick() || windows.elapsed != actual.elapsed ||
                             windows.resumes != actual.resumes)) {
                prepared = false;
                registry.Abort();
            }
            windows = std::move(actual);
        }
        ordinary = deferred.empty() && pending.empty() && windows.resumes.empty() &&
                   windows.elapsed.size() == schedule.due.size();
        due.clear();
        for (const auto& [key, elapsed] : windows.elapsed) {
            ordinary = ordinary && elapsed == 1;
            if (elapsed != 0) {
                due.push_back(key);
            }
        }
    }
    static RegionConsumerGate
    Gate(GameSession& session, const entt::registry& candidate, const FoliageStep* step) {
        if (!session.m_activeRegionsEnabled) {
            return RegionConsumerGate(RegionConsumerGate::PlantIdentity::Simulation);
        }
        if (session.m_authorityProfile.elapsed_consumers) {
            return RegionConsumerGate(candidate,
                                      session.m_foliageStep->due,
                                      session.m_consumerGateScratch,
                                      RegionConsumerGate::PlantIdentity::Simulation,
                                      RegionElapsedTicks(session.m_foliageStep->windows.elapsed),
                                      session.m_worldClock.tick(),
                                      step ? &step->plant_windows : nullptr);
        }
        const auto& owners = step ? step->due : session.m_regionSchedule.due;
        return RegionConsumerGate(candidate,
                                  owners,
                                  session.m_consumerGateScratch,
                                  RegionConsumerGate::PlantIdentity::Simulation);
    }
    void AdvanceReplay() {
        if (advanced || !replay || replay->remaining_steps() == 0) {
            return;
        }
        advanced = true;
        const auto remaining = replay->remaining_steps();
        for (const auto& [key, work] : replay->Advance(registry.registry(), pages)) {
            replay_work[key] += work;
        }
        advanced_steps = remaining - replay->remaining_steps();
        replay_cell_visits = replay->work().evolved_cells;
        preparation_pages = staged_pages + replay->work().preparation_pages;
    }
    void FinishLiveTick(std::span<const RegionKey> live_owners) {
        // Late arrivals may add a new owner to the last step of a replay.
        if (!replay && !live_owners.empty()) {
            StartReplay();
        }
        if (replay) {
            for (const auto& [key, work] :
                 replay->FinishLiveTick(registry.registry(), pages, live_owners)) {
                replay_work[key] += work;
            }
            interiors = replay->ReleaseOwners();
            replay_cell_visits = replay->work().evolved_cells;
            preparation_pages = staged_pages + replay->work().preparation_pages;
        } else {
            // Every field window is one live tick. Use the retained map directly
            // without constructing a second due map or historical start buckets.
            Interior live(std::move(interiors));
            if (!plant_windows.empty()) {
                live.BindPlants(plant_windows, target_tick);
            }
            if (!field_windows.empty()) {
                replay_work = live.LiveStep(registry.registry(), pages, field_windows);
            }
            interiors = live.ReleaseOwners();
            replay_cell_visits = live.work().evolved_cells;
            preparation_pages = staged_pages + live.work().preparation_pages;
        }
        index_work.captured_pages += staged_pages;
        index_work.flattened_pages += preparation_pages - staged_pages;
    }
    // Replay stalls the next simulation tick, not the host update. Only the
    // participating cadence buckets are visited. Pending persistence is refused.
    static bool ReadyForTick(GameSession& session) {
        Initialize(session);
        if (!session.m_activeRegionsEnabled) {
            return true;
        }
        auto& step = *session.m_foliageStep;
        step.advanced = false;
        step.advanced_steps = 0;
        if (!step.blocked) {
            return true;
        }
        if (!step.prepared) {
            if (!session.m_worldClock.can_advance(1)) {
                throw std::overflow_error("World clock tick limit reached");
            }
            auto clock = session.m_worldClock;
            clock.set_tick(clock.tick() + 1);
            const auto& ledger = session.m_activeRegionLedger;
            if (session.m_rebuildFoliageEachTick) {
                step.RebuildReferenceSchedule(ledger);
            } else {
                // The first ambient publication can add owners after scheduling.
                // A blocked replay selects its windows before the next due list.
                for (const auto key : step.storm_handover_owners) {
                    step.IndexNewOwner(key, ledger);
                }
                // Weather and other consumers can admit owners after scheduling.
                // Preflight must see their cadence before the next due list exists.
                // A thawed owner takes the same path as a scheduled transition.
                for (const auto key : ledger.owners_since_schedule()) {
                    const auto& record = ledger.records().at(key);
                    step.RemoveCadence(key);
                    step.IndexOwner(key, record);
                    if (record.frozen_at != 0 && record.state != RegionState::Frozen) {
                        step.pending.insert(key);
                    }
                }
            }
            std::set<RegionKey> selected(step.deferred);
            for (const auto& [shift, phases] : step.cadence_owners) {
                const auto phase =
                    static_cast<std::uint32_t>(clock.tick() & ((std::uint64_t{1} << shift) - 1));
                const auto found = phases.find(phase);
                if (found != phases.end()) {
                    selected.insert(found->second.begin(), found->second.end());
                }
            }
            const std::vector<RegionKey> owners(selected.begin(), selected.end());
            step.windows = luminumbra::foliage::BuildRegionalFoliageWindows(
                ledger, owners, step.last_ticks, step.pending, clock);
            step.index_work.windows += step.windows.elapsed.size();
            step.Begin(session, true, clock, nullptr);
        }
        step.AdvanceReplay();
        return step.replay->remaining_history_steps() == 0 &&
               step.advanced_steps < luminumbra::foliage::FoliageWindowReplay::kStepBudget;
    }
    static bool PauseBatch(GameSession& session,
                           const luminumbra::core::SimulationClock& prior_clock,
                           std::uint32_t completed) {
        if (!session.m_activeRegionsEnabled || !session.m_foliageStep->blocked) {
            return false;
        }
        // The host clock planned the whole batch before its first tick. Retain
        // only completed ticks and the prior fractional accumulator while replay
        // waits; discard the rest of this frame just as ReadyForTick does.
        // This loop is bounded by SimulationClock's catch-up cap (four ticks).
        auto clock = prior_clock;
        for (std::uint32_t tick = 0; tick < completed; ++tick) {
            clock.advance(clock.fixed_dt());
        }
        session.m_simulationClock = clock;
        return true;
    }
    // Defined below, where the schedule is complete.
    static ExecutionTrace* CropTrace(GameSession& session);
    // Runs the crop lifecycle against the stage allocator and latches exhaustion as a fault.
    static void RunCropLifecycle(GameSession& session,
                                 FoliageStep* step,
                                 entt::registry& registry,
                                 std::uint64_t tick,
                                 const RegionConsumerGate& gate,
                                 bool elapsed_consumers) {
        namespace fol = luminumbra::foliage;
        auto& allocator = step ? step->registry.identity_allocator() : session.m_activeRegionLedger;
        auto* trace = CropTrace(session);
        const auto lifecycle =
            elapsed_consumers
                ? fol::RunCropLifecycleRegional(registry, tick, gate, 0, allocator, trace)
                : fol::RunCropLifecycleOnTick(registry, tick, 0, gate, allocator, trace);
        if (lifecycle.identity_exhausted)
            session.LatchRegionFault(tick, "persistent id space exhausted");
    }
    static FoliageStep* Prepare(GameSession& session) {
        if (!session.m_activeRegionsEnabled) {
            return nullptr;
        }
        auto& step = *session.m_foliageStep;
        if (!session.m_authorityProfile.elapsed_consumers) {
            step.CaptureWindows(session);
        }
        if (step.prepared &&
            !std::all_of(step.states.begin(), step.states.end(), [&](const auto& entry) {
                const auto found = session.m_activeRegionLedger.records().find(entry.first);
                return found != session.m_activeRegionLedger.records().end() &&
                       entry.second == std::pair{found->second.state,
                                                 std::pair{found->second.cadence_shift,
                                                           found->second.cadence_phase}};
            })) {
            // Scheduling may freeze an owner or wake another while preparing the
            // next tick. Rebuild from committed state, never publish stale work.
            step.prepared = false;
            step.registry.Abort();
        }
        if (!step.prepared) {
            step.Begin(session,
                       false,
                       session.m_worldClock,
                       session.m_registry.ctx().find<luminumbra::ai::CreatureTickAdmission>());
        } else {
            // Early tick consumers move creatures and may allocate identities.
            // Refresh their live payloads; only feeder absorption changed during
            // historical replay, whose sources stayed sealed between updates.
            step.participants.ApplyChanges(session, false);
            auto selected = step.participants.Select(
                step.windows,
                session.m_registry.ctx().find<luminumbra::ai::CreatureTickAdmission>(),
                session,
                session.m_worldClock,
                step.plant_windows,
                true,
                session.m_rebuildFoliageEachTick);
            for (auto entity :
                 step.registry.registry().view<const Components::SoilFeederComponent>()) {
                if (auto* feeder = selected.try_get<Components::SoilFeederComponent>(entity)) {
                    *feeder =
                        step.registry.registry().get<const Components::SoilFeederComponent>(entity);
                }
            }
            step.has_registry_work = luminumbra::foliage::FoliageRegistryStage::HasWork(
                selected, session.m_authorityProfile.elapsed_consumers);
            step.registry.Abort();
            step.registry.Begin(selected,
                                session.m_activeRegionLedger,
                                session.m_authorityProfile.elapsed_consumers);
        }
        // A newly discovered long window waits for preflight on the next update.
        // Do not consume a partial tick into the isolated candidate here.
        if (step.replay && (step.replay->remaining_steps() >
                                luminumbra::foliage::FoliageWindowReplay::kStepBudget ||
                            (step.advanced && step.replay->remaining_history_steps() != 0))) {
            step.blocked = true;
            step.deferred.clear();
            for (const auto& [key, elapsed] : step.field_windows) {
                if (elapsed > luminumbra::foliage::FoliageWindowReplay::kStepBudget) {
                    step.deferred.insert(key);
                }
            }
            step.prepared = false;
            step.registry.Abort();
            if (!step.RestoreUnpublishedTicks(session)) {
                throw std::runtime_error("Foliage stamp rollback refused");
            }
            // Only the deferred keys survive. The cursor and its private pages
            // will be captured again for the next tick's actual windows.
            step.replay.reset();
            step.ResetCandidate();
            step.RebuildFieldOwners(session);
            step.participants.RestorePlantCounts();
            step.ReconcileLiveDeadlines(session);
            return nullptr;
        }
        if (!step.RestoreUnpublishedTicks(session)) {
            throw std::runtime_error("Foliage stamp rollback refused");
        }
        step.AdvanceReplay();
        auto live_owners = step.AdmitLiveSources(session);
        step.AdmitHistoricalBorders(session, live_owners);
        step.border_fluxes =
            luminumbra::foliage::FoliageBorderFluxes(step.pages.irrigation(), step.borders);
        step.FinishLiveTick(live_owners);
        for (const auto& [key, work] : step.replay_work) {
            session.m_regionCompletedWork.push_back({key, 0, 0, 0, work});
        }
        for (const auto& [key, work] : luminumbra::foliage::ExchangeFoliageBorders(
                 step.pages, step.border_fluxes, step.borders)) {
            session.m_regionCompletedWork.push_back({key, 0, 0, 0, work});
        }
        step.blocked = false;
        step.deferred.clear();
        // Border exchange is the only writer after interior evolution. Synchronize
        // its endpoints before allowing the ordered cells to survive publication.
        for (const auto& [cell, next] : step.borders) {
            for (const auto endpoint : {cell, next}) {
                const auto owner = FieldPageState::region_of_scent_cell(endpoint);
                step.interiors.at(owner).moisture.at(endpoint) =
                    step.pages.irrigation().sample(endpoint, 0);
            }
        }
        if (!step.has_registry_work && step.pages.empty() && step.windows.resumes.empty()) {
            step.prepared = false;
            step.registry.Abort();
            // Idle callbacks run before commit. Expose the live roster against
            // restored stamps, without advancing any owner's clock early.
            step.ReconcileLiveDeadlines(session);
            return nullptr;
        }
        step.active = true;
        return &step;
    }
    void DiscoverBorders(const FieldPageState& source,
                         const std::map<RegionKey, ActiveRegionRecord>& records) {
        // At most kMaxRegions admitted owners; dormant index entries are not traversed.
        border_scratch.clear();
        for (const auto& [key, elapsed] : windows.elapsed) {
            const auto indexed = border_owners.find(records.at(key).cadence_shift);
            if (elapsed != 0 && indexed != border_owners.end() && indexed->second.contains(key)) {
                border_scratch.push_back(key);
            }
        }
        const auto revision = pages.irrigation().edge_revision();
        if (border_revision == revision && border_scratch == border_sources) {
            return;
        }
        border_sources.swap(border_scratch);
        border_revision = revision;
        index_work.border_scans += border_sources.size();
        borders = luminumbra::foliage::SelectFoliageBorderEdges(
            luminumbra::foliage::FoliageBorderEdges(source, records, border_sources, true),
            records,
            target_tick);
        std::erase_if(borders, [&](const auto& edge) {
            for (const auto endpoint : {edge.first, edge.second}) {
                const auto window =
                    windows.elapsed.find(FieldPageState::region_of_scent_cell(endpoint));
                if (window == windows.elapsed.end() || window->second == 0) {
                    return true;
                }
            }
            return false;
        });
    }
    bool AdmitLivePage(ScentCellKey cell, bool soil) {
        const auto floor16 = [](int value) {
            return value >= 0 ? value / 16 : (value - 15) / 16;
        };
        const auto& channel = soil ? pages.soil() : pages.irrigation();
        const auto page = channel.pages().find({floor16(cell.x), floor16(cell.z)});
        const bool complete =
            page != channel.pages().end() &&
            std::all_of(page->second.mask.begin(), page->second.mask.end(), [](auto mask) {
                return mask == std::numeric_limits<std::uint64_t>::max();
            });
        if (!complete && !luminumbra::foliage::ActivateFoliagePage(pages, cell, soil)) {
            throw std::runtime_error("Live foliage page admission refused");
        }
        return !complete;
    }
    void AdmitHistoricalBorders(const GameSession& session, std::vector<RegionKey>& live_owners) {
        // History can wet an initially dry boundary. Discover from the completed
        // candidate, then admit privately before flux or live topology preparation.
        if (session.m_rebuildFoliageEachTick) {
            border_revision.reset();
        }
        DiscoverBorders(pages, session.m_activeRegionLedger.records());
        // At most two endpoints per discovered edge (2048 per due owner).
        // Complete pages are probed once per endpoint and never re-expanded.
        for (const auto& [cell, next] : borders) {
            for (const auto endpoint : {cell, next}) {
                const auto owner = FieldPageState::region_of_scent_cell(endpoint);
                staged_owners.insert(owner);
                if (AdmitLivePage(endpoint, false)) {
                    live_owners.push_back(owner);
                }
                field_owners.insert(owner);
                border_owners[session.m_activeRegionLedger.records().at(owner).cadence_shift]
                    .insert(owner);
            }
        }
        if (!session.m_fieldPages.can_adopt_foliage(pages)) {
            throw std::runtime_error("Foliage page capacity reached");
        }
        std::sort(live_owners.begin(), live_owners.end());
        live_owners.erase(std::unique(live_owners.begin(), live_owners.end()), live_owners.end());
    }
    std::vector<RegionKey> AdmitLiveSources(const GameSession& session) {
        std::set<RegionKey> owners;
        if (!has_registry_work) {
            return {};
        }
        const auto& selected = registry.registry();
        const auto admit = [&](entt::entity entity, bool soil) {
            const auto plant = plant_windows.find(entity);
            if (plant != plant_windows.end() && !plant->second) {
                return;
            }
            const auto* transform = selected.try_get<const Components::TransformComponent>(entity);
            if (!transform || !ActiveRegionLedger::valid_anchor(transform->position)) {
                return;
            }
            const auto cell = luminumbra::foliage::FoliageCell(transform->position);
            const auto owner = FieldPageState::region_of_scent_cell(cell);
            const auto window = windows.elapsed.find(owner);
            if (window == windows.elapsed.end() || window->second == 0) {
                return;
            }
            const auto* identity = selected.try_get<const Components::PlantRegionComponent>(entity);
            if (identity && RegionKey{identity->owner_x, identity->owner_z} != owner) {
                return;
            }
            staged_owners.insert(owner);
            if (AdmitLivePage(cell, soil)) {
                owners.insert(owner);
            }
            field_owners.insert(owner);
            if (!soil) {
                border_owners[session.m_activeRegionLedger.records().at(owner).cadence_shift]
                    .insert(owner);
            }
        };
        for (const auto entity : selected.view<const Components::PlantTag,
                                               const Components::SoilFeederComponent,
                                               const Components::PlantGrowthComponent>()) {
            admit(entity, true);
        }
        for (const auto entity : selected.view<const Components::WaterSourceComponent>()) {
            admit(entity, false);
        }
        if (!session.m_fieldPages.can_adopt_foliage(pages)) {
            throw std::runtime_error("Foliage page capacity reached");
        }
        return {owners.begin(), owners.end()};
    }
    bool RestoreUnpublishedTicks(GameSession& session) const noexcept {
        auto& ledger = session.m_activeRegionLedger;
        // Use the ledger's retained result: the session copy may itself have
        // refused allocation after scheduling published its record changes.
        const auto* schedule = ledger.last_schedule();
        const bool scheduled = incomplete && ledger.tick() == session.m_worldClock.tick();
        const bool unpublished = !committed && target_tick > published_tick;
        if (scheduled && (!schedule || schedule->tick != ledger.tick() ||
                          schedule->prior_ticks.size() != schedule->due.size())) {
            return false;
        }
        // Missing owners, changed resume tokens, or a frozen stamp requiring
        // mutation cannot be restored:
        // keep persistence fenced rather than save an unverifiable history.
        // Two passes validate before changing any stamp. Both are bounded by
        // due owners and the retained replay window, never the resident world.
        const auto restore = [&](bool apply) {
            const auto stamp = [&](RegionKey key, std::uint64_t tick) {
                const auto owner = ledger.records().find(key);
                if (owner == ledger.records().end() || tick > ledger.tick()) {
                    return false;
                }
                if (owner->second.state == RegionState::Frozen) {
                    return owner->second.last_ticked == tick;
                }
                return !apply || ledger.set_foliage_tick(key, tick);
            };
            if (unpublished) {
                for (const auto& [key, token] : windows.resumes) {
                    const auto owner = ledger.records().find(key);
                    if (owner == ledger.records().end() || owner->second.frozen_at != token) {
                        return false;
                    }
                }
                for (const auto& [key, elapsed] : windows.elapsed) {
                    const auto prior = committed_ticks.find(key);
                    if (prior == committed_ticks.end() || !stamp(key, prior->second)) {
                        return false;
                    }
                }
            }
            if (scheduled && schedule) {
                for (std::size_t index = 0; index < schedule->due.size(); ++index) {
                    const auto key = schedule->due[index];
                    const auto prior = committed_ticks.find(key);
                    if (!stamp(key,
                               prior == committed_ticks.end() ? schedule->prior_ticks[index]
                                                              : prior->second)) {
                        return false;
                    }
                }
            }
            return true;
        };
        return restore(false) && restore(true);
    }
    static std::int32_t Sample(const GameSession& session, const Vec3& position, bool soil) {
        namespace fol = luminumbra::foliage;
        if (session.m_activeRegionsEnabled) {
            const auto& pages = session.m_foliageStep->pages;
            return (soil ? pages.soil() : pages.irrigation())
                .sample(fol::FoliageCell(position), soil ? FieldPageState::kSoilBaseline : 0);
        }
        const auto x = session.m_metadata.spawnPoint.x - 128.0f;
        const auto z = session.m_metadata.spawnPoint.z - 128.0f;
        if (soil) {
            return fol::NutrientAt(*session.m_soilGrid, position.x, position.z, x, z, 1.0f);
        }
        return fol::MoistureAt(*session.m_irrigationGrid, position.x, position.z, x, z, 1.0f);
    }
    void PreparePublication(GameSession& session) {
        for (auto entity :
             registry.registry()
                 .view<Components::PlantRegionComponent, Components::PlantGrowthComponent>()) {
            auto& owner = registry.registry().get<Components::PlantRegionComponent>(entity);
            if (windows.elapsed.contains({owner.owner_x, owner.owner_z}) ||
                plant_windows.contains(entity)) {
                owner.region_stamp = session.m_worldClock.tick();
                registry.registry().get<Components::PlantGrowthComponent>(entity).last_tick =
                    session.m_worldClock.tick();
            }
        }
        if (!session.m_fieldPages.can_adopt_foliage(pages)) {
            throw std::runtime_error("Foliage page capacity reached");
        }
        if (session.m_rebuildFoliageEachTick) {
            changes = pages.foliage_snapshot();
        } else {
            pages.prepare_foliage_changes(changes);
        }
        registry.PreparePublication(session.m_registry);
        participants.ReservePublication(registry.birth_handles());
        if (session.m_rebuildFoliageEachTick) {
            return;
        }
        participants.AddStagedPlants(registry.registry(), persistence_owner_visits);
        PrepareInputDeadlines(session, true);
    }
    void ReconcileLiveDeadlines(GameSession& session) {
        if (session.m_rebuildFoliageEachTick) {
            RebuildPublishedDeadlines(session);
        } else {
            PrepareInputDeadlines(session, false);
            PublishInputDeadlines();
        }
        UpdateFarmingGate(session);
    }
    void PrepareIdlePublication(GameSession& session) {
        // A callback can plant or remove the last plant before idle publication.
        if (participants.HasChanges()) {
            participants.ApplyChanges(session, false);
        }
        if (!session.m_rebuildFoliageEachTick) {
            PrepareInputDeadlines(session, true);
        }
    }
    void PrepareInputDeadlines(GameSession& session, bool advancing) {
        const auto tick = session.m_worldClock.tick();
        const auto& ledger = session.m_activeRegionLedger;
        deadlines.Expire(tick);
        publication_deadlines = {};
        // Regional publication advances the field stamp. Species-only work
        // changes ownership but leaves that stamp exactly where it was.
        for (const auto& [key, elapsed] : windows.elapsed) {
            if (field_owners.contains(key) || participants.HasSurvivingPlants(key)) {
                publication_deadlines.Include(key, ledger, tick, advancing);
            }
        }
        for (const auto& [key, plants] : participants.PublicationPlants()) {
            if (!windows.elapsed.contains(key) && (plants != 0 || field_owners.contains(key))) {
                publication_deadlines.Include(key, ledger, tick, false);
            }
        }
    }
    void PublishInputDeadlines() noexcept {
        for (const auto& [key, elapsed] : windows.elapsed) {
            deadlines.Remove(key);
        }
        for (const auto& [key, plants] : participants.PublicationPlants()) {
            if (!windows.elapsed.contains(key)) {
                deadlines.Remove(key);
            }
        }
        deadlines.Merge(publication_deadlines);
    }
    void Commit(GameSession& session) noexcept {
        registry.Commit(session.m_registry);
        session.m_fieldPages.adopt_foliage(std::move(changes));
        // Publish completion before the acknowledgement so the stamp covers the window.
        session.m_activeRegionLedger.commit_foliage_completions();
        for (const auto& [key, token] : windows.resumes) {
            session.m_activeRegionLedger.acknowledge_resume(key, token);
            if (!session.m_rebuildFoliageEachTick) {
                pending.erase(key);
            }
        }
        CommitTicks(session);
        published_tick = session.m_worldClock.tick();
        active = false;
        prepared = false;
        replay.reset();
        UpdateFarmingGate(session);
    }
    void CommitTicks(GameSession& session) noexcept {
        if (!session.m_rebuildFoliageEachTick) {
            PublishInputDeadlines();
        }
        participants.Published();
        for (const auto& [key, elapsed] : windows.elapsed) {
            last_ticks.find(key)->second = session.m_worldClock.tick();
            committed_ticks.find(key)->second = session.m_worldClock.tick();
            session.m_activeRegionLedger.set_foliage_tick(key, session.m_worldClock.tick());
        }
        incomplete = false;
        soil_revision = session.m_fieldPages.soil().revision();
        irrigation_revision = session.m_fieldPages.irrigation().revision();
        committed = true;
        UpdateFarmingGate(session);
    }
    void CompleteIdleTicks(GameSession& session) noexcept {
        if (blocked) {
            RestoreUnpublishedTicks(session);
        } else {
            CommitTicks(session);
        }
    }
    struct Guard {
        GameSession& session;
        ~Guard() {
            if (auto* step = session.m_foliageStep.get();
                step && (step->incomplete || step->prepared)) {
                step->blocked = true;
                step->registry.Abort();
                step->active = false;
                step->prepared = false;
                step->replay.reset();
            }
            if (auto* step = session.m_foliageStep.get();
                step && step->published_tick != session.m_worldClock.tick()) {
                step->RestoreUnpublishedTicks(session);
            }
        }
    };
};

GameSession::FoliageIndexWork GameSession::GetFoliageIndexWork() const {
    if (!m_foliageStep) {
        return {};
    }
    auto result = m_foliageStep->index_work;
    result.members = m_foliageStep->participants.member_changes();
    return result;
}

bool GameSession::SameFoliageIndexes(const GameSession& other, std::string* mismatch) const {
    if (mismatch) {
        mismatch->clear();
    }
    bool same = true;
    const auto check = [&](bool equal, std::string_view part) {
        if (equal) {
            return;
        }
        same = false;
        if (mismatch) {
            if (!mismatch->empty()) {
                *mismatch += ", ";
            }
            *mismatch += part;
        }
    };
    if (!m_foliageStep || !other.m_foliageStep) {
        check(!m_foliageStep && !other.m_foliageStep, "foliage_step");
        return same;
    }
    const auto& a = *m_foliageStep;
    const auto& b = *other.m_foliageStep;
    check(a.target_tick == b.target_tick, "target_tick");
    check(a.blocked == b.blocked, "blocked");
    check(a.prepared == b.prepared, "prepared");
    check(a.committed == b.committed, "committed");
    check(a.incomplete == b.incomplete, "incomplete");
    check(a.deferred == b.deferred, "deferred");
    check(a.replay_work == b.replay_work, "replay_work");
    if (a.prepared && b.prepared) {
        if (!a.replay || !b.replay) {
            check(false, "replay");
        } else {
            check(a.replay->SameProgress(*b.replay), "replay.progress");
        }
        check(a.advanced == b.advanced, "advanced");
        check(a.advanced_steps == b.advanced_steps, "advanced_steps");
        check(a.states == b.states, "states");
        check(m_fieldPages.soil().pages() == other.m_fieldPages.soil().pages(), "live_soil_pages");
        check(m_fieldPages.irrigation().pages() == other.m_fieldPages.irrigation().pages(),
              "live_irrigation_pages");
    }
    const auto matches = [](const FoliageStep& step, const FieldPageState& live) {
        if (step.prepared && !step.replay) {
            return false;
        }
        namespace fol = luminumbra::foliage;
        const auto& owners = step.prepared ? step.replay->owners() : step.interiors;
        for (const auto& [key, elapsed] : step.field_windows) {
            if (elapsed != 0 && !owners.contains(key)) {
                return false;
            }
        }
        for (const auto& [key, owner] : owners) {
            // Dormant interiors can accompany a cursor but have no candidate pages.
            const auto& source =
                step.prepared && step.staged_owners.contains(key) ? step.pages : live;
            const fol::FlatFoliageCells soil(source.soil(), key);
            fol::FlatFoliageCells moisture(source.irrigation(), key);
            moisture.PrepareIrrigation();
            if (!owner.soil_ready || !owner.moisture_ready || !owner.soil.SameWindow(soil) ||
                !owner.moisture.SameWindow(moisture)) {
                return false;
            }
        }
        return true;
    };
    a.participants.Compare(b.participants, check);
    check(a.windows.elapsed == b.windows.elapsed, "windows.elapsed");
    check(a.windows.resumes == b.windows.resumes, "windows.resumes");
    check(a.due == b.due, "due");
    check(a.plant_windows == b.plant_windows, "plant_windows");
    check(a.field_windows == b.field_windows, "field_windows");
    check(a.staged_owners == b.staged_owners, "staged_owners");
    check(a.borders == b.borders, "borders");
    check(a.field_owners == b.field_owners, "field_owners");
    check(a.border_owners == b.border_owners, "border_owners");
    check(a.cadences == b.cadences, "cadences");
    check(a.cadence_owners == b.cadence_owners, "cadence_owners");
    check(a.pending == b.pending, "pending");
    check(a.last_ticks == b.last_ticks, "last_ticks");
    check(a.committed_ticks == b.committed_ticks, "committed_ticks");
    check(a.deadlines == b.deadlines, "deadlines");
    check(a.pages.soil().pages() == b.pages.soil().pages(), "pages.soil");
    check(a.pages.irrigation().pages() == b.pages.irrigation().pages(), "pages.irrigation");
    check(matches(a, m_fieldPages), "interiors.left");
    check(matches(b, other.m_fieldPages), "interiors.right");
    return same;
}

std::uint64_t GameSession::GetFoliageSelectionVisits() const {
    return m_foliageStep ? m_foliageStep->participants.visits() : 0;
}
std::uint64_t GameSession::GetFoliageRegistryStageVisits() const {
    return m_foliageStep ? m_foliageStep->registry.visits() : 0;
}
std::uint64_t GameSession::GetFoliageRegistryPublications() const {
    return m_foliageStep ? m_foliageStep->registry.publications() : 0;
}
std::uint64_t GameSession::GetFoliagePersistenceOwnerVisits() const {
    return m_foliageStep ? m_foliageStep->persistence_owner_visits : 0;
}
std::size_t GameSession::GetFoliageHistorySize() const {
    return m_foliageStep ? m_foliageStep->last_ticks.size() : 0;
}
std::uint32_t GameSession::GetFoliageReplayRemainingSteps() const {
    return m_foliageStep && m_foliageStep->replay ? m_foliageStep->replay->remaining_steps() : 0;
}
std::uint64_t GameSession::GetFoliageReplayCellVisits() const {
    return m_foliageStep ? m_foliageStep->replay_cell_visits : 0;
}
std::uint64_t GameSession::GetFoliageReplayPreparationPages() const {
    return m_foliageStep ? m_foliageStep->preparation_pages : 0;
}
std::uint64_t GameSession::GetPlantTerrainQueryMisses() const {
    return m_plantTerrainCache ? m_plantTerrainCache->misses() : 0;
}
const luminumbra::foliage::SoilGrid* GameSession::GetFoliageSoilGrid() const {
    return m_soilGrid.get();
}
const luminumbra::foliage::IrrigationGrid* GameSession::GetFoliageIrrigationGrid() const {
    return m_irrigationGrid.get();
}
std::int32_t GameSession::GetFoliageMoisture(const Vec3& position) const {
    if (m_activeRegionsEnabled)
        return m_fieldPages.irrigation().sample(luminumbra::foliage::FoliageCell(position), 0);
    return m_irrigationGrid ? FoliageStep::Sample(*this, position, false) : 0;
}

struct GameSession::RegionalEnergyStep {
    luminumbra::fields::EnergyFieldState::RegionalTick transaction;
    std::vector<RegionKey> due;
    struct Guard {
        RegionalEnergyStep* step;
        ~Guard() {
            if (step)
                step->transaction.rollback();
        }
    };
};

struct GameSession::WorldPreparation {
    WorldPreparationOptions options;
    std::stop_token stop;
    std::string error;
    WorldMetadata metadata;
    TerrainPresetLoadResult preset;
    std::shared_ptr<const luminumbra::ai::DistantPolicy> policy;
    std::string preset_json;
    fs::path state_directory;
    LoadedWorldState loaded;
    std::optional<std::vector<IVec3>> initial_chunks;
    int world_seed = 0;
    bool create = false;
    bool state_only = false;
    bool transient = false;
    bool has_spawn_point = false;
    bool ready = false;
};

GameSession::WorldPreparationOptions GameSession::CaptureWorldPreparationOptions() const {
    return {.root_path = m_rootPath,
            .save_root = GetSaveRootPath(),
            .configured_save_root = GetSaveRootPath(),
            .required_assets = m_requiredClientAssets,
            .wanted_chunks = m_activeRegionsEnabled && m_worldSystem
                                 ? m_worldSystem->GetInitialChunkLoadList(m_metadata.spawnPoint)
                                 : std::vector<IVec3>{},
            .ledger_config = m_activeRegionLedger.config(),
            .scheduler_override = m_regionSchedulerOverride,
            .weather_schedule = m_weatherSchedule,
            .energy_anchor = m_metadata.spawnPoint,
            .simulation_tick = GetSimulationTickCount(),
            .world_revision = WorldRevision(),
            .active_regions = m_activeRegionsEnabled,
            .regional_water = RegionalWaterEnabled(),
            .aether_state = m_aetherStateEnabled,
            .job_system_available = m_jobSystem != nullptr,
            .transient_creation = false,
            .owner_continuation = m_continuationOptions.owner_continuation,
            .body_plan = m_continuationOptions.body_plan,
            .body_identity = BodyContinuationIdentity(),
            .saved_preset_checksum = m_continuationOptions.body_plan
                                         ? Persistence::StableChecksum(m_savedPresetJson)
                                         : std::string{},
            .owner_world_seed = m_numericSeed,
            .owner_terrain = m_worldSystem && m_continuationOptions.owner_continuation
                                 ? std::make_shared<TerrainGenParams>(m_worldSystem->get_params())
                                 : nullptr,
            .owner_spawn_point = m_metadata.spawnPoint,
            .owner_preset_identity = m_presetContentHash.substr(0, 16),
            .owner_roster_count = m_ownerRosterCount,
            .owner_moving_anchor = m_ownerMovingAnchor,
            .owner_water_smoke = m_ownerWaterSmoke,
            .container_tables = m_containerTables,
            .items = m_items,
            .rock_fields = m_rockFieldSource,
            .scene_solids = m_sceneSolidSource,
            .rock_kit_required = m_rockKitRequired,
            .fractures = m_destruction.fracture_library(),
            .content_roots = m_contentRoots,
            .components = RegisteredComponents()};
}

std::vector<IVec3> GameSession::TakeInitialChunkLoadList() {
    if (m_preparedInitialChunks) {
        auto result = std::move(*m_preparedInitialChunks);
        m_preparedInitialChunks.reset();
        return result;
    }
    return m_worldSystem ? m_worldSystem->GetInitialChunkLoadList(m_metadata.spawnPoint)
                         : std::vector<IVec3>{};
}

std::string GameSession::WorldPreparationError(const WorldPreparation& prepared) {
    return prepared.stop.stop_requested() ? "Saved-world validation cancelled." : prepared.error;
}

bool GameSession::AdoptPreparedWorld(const std::shared_ptr<WorldPreparation>& prepared,
                                     Persistence::CreatedWorldArtifacts* artifacts) {
    if (!prepared ||
        (!prepared->create && (!IsSimulationTickBoundary() || FoliageStep::LoadPending(*this))))
        return false;
    m_worldOpenError = WorldPreparationError(*prepared);
    if (!prepared->ready || !m_worldOpenError.empty())
        return false;
    if (!m_jobSystem) {
        m_worldOpenError = prepared->create ? "JobSystem not set before creating world."
                                            : "JobSystem not set before loading world.";
        return false;
    }
    const auto& options = prepared->options;
    if (options.root_path != m_rootPath || options.configured_save_root != GetSaveRootPath() ||
        options.required_assets != m_requiredClientAssets ||
        options.content_roots != m_contentRoots || options.components != RegisteredComponents() ||
        options.items != m_items || options.fractures != m_destruction.fracture_library() ||
        options.active_regions != m_activeRegionsEnabled ||
        options.regional_water != RegionalWaterEnabled() ||
        options.aether_state != m_aetherStateEnabled ||
        options.ledger_config != m_activeRegionLedger.config() ||
        options.scheduler_override != m_regionSchedulerOverride ||
        options.weather_schedule != m_weatherSchedule ||
        options.owner_continuation != m_continuationOptions.owner_continuation ||
        options.body_plan != m_continuationOptions.body_plan ||
        options.body_identity != BodyContinuationIdentity() ||
        options.owner_roster_count != m_ownerRosterCount ||
        options.owner_moving_anchor != m_ownerMovingAnchor ||
        options.owner_water_smoke != m_ownerWaterSmoke ||
        (prepared->state_only &&
         (!m_worldUsable || !m_worldSystem || options.world_revision != WorldRevision()))) {
        m_worldOpenError = "World preparation no longer matches session configuration.";
        return false;
    }
    if (!prepared->create && options.active_regions) {
        const auto& policy = prepared->state_only ? m_distantPolicy : prepared->policy;
        auto& loaded = prepared->loaded;
        if (!AdmitSessionCreatures(loaded.creatures,
                                   policy.get(),
                                   loaded.ledger ? &*loaded.ledger : nullptr,
                                   m_worldOpenError))
            return false;
    }
    // Install before any durable creation writes or publication of replacement state.
    const auto& schedule = prepared->create ? m_weatherSchedule : prepared->loaded.weather_schedule;
    if (prepared->create || m_weatherSchedule || schedule) {
        const int seed = prepared->create ? static_cast<int>(prepared->metadata.resolvedSeed)
                                          : (prepared->state_only ? static_cast<int>(m_numericSeed)
                                                                  : prepared->world_seed);
        prepared->loaded.weather_system = PrepareWeatherSystem(seed, schedule, m_worldOpenError);
        if (!prepared->loaded.weather_system) {
            return false;
        }
    }
    if (prepared->state_only && prepared->loaded.continuation &&
        HasUnboundCreatureControllers(m_registry)) {
        m_worldOpenError = "Owner continuation cannot replace unbound creature controllers.";
        return false;
    }
    // Consuming a prepared result twice must never replace live state twice.
    prepared->ready = false;
    if (prepared->state_only) {
        if (!AdmitRosterReplacement(prepared->loaded))
            return false;
        AdoptWorldStateFrom(prepared->state_directory, prepared->loaded);
        return true;
    }
    return prepared->create ? AdoptCreatedWorld(*prepared, artifacts) : AdoptLoadedWorld(*prepared);
}

// The session owns its systems. The graph holds identifiers only, so all references
// to candidates, admission windows and telemetry stay within the current fixed tick.
struct GameSession::SimulationSchedule {
    luminumbra::foliage::PlantHashScratch plant_hash;
    ModuleRegistry modules;
    PhaseScheduler scheduler;
    ExecutionTrace ecology_trace;
    ExecutionTrace crop_trace;

    // Kept so that a module can join or leave by compiling a complete new graph.
    std::vector<std::string> phases;
    std::vector<PhaseTask> core_tasks;
    struct RegisteredModule {
        std::string owner;
        std::vector<SessionTask> tasks;
        std::optional<SessionModuleState> checkpoint;
        std::vector<std::string> components;
        std::uint64_t content_digest = 0;
        bool reports_plant_edits = false;
        void* state = nullptr;
        void (*grown_changed)(void*, const World::GrownChange&) noexcept = nullptr;
    };
    std::vector<RegisteredModule> session_modules;
    ComponentRegistry components;
    // Values that a module keeps by identity must not outlive their entity.
    void ForgetEntity(entt::registry& registry, entt::entity entity) noexcept {
        components.Forget(registry.get<Components::SimulationIdentityComponent>(entity).id);
    }
    // A start or stop hook runs. Set while the graph and the registry may differ.
    bool changing_modules = false;

    // The registry borrows these hooks until the module stops.
    struct ModuleHooks {
        std::string owner;
        SimulationSchedule* schedule;
        GameSession* session;
        void* state;
        bool (*start)(void*, GameSession&, ModuleRegistry&) noexcept;
        void (*stop)(void*, GameSession&) noexcept;

        static bool Start(void* context) noexcept {
            auto& hooks = *static_cast<ModuleHooks*>(context);
            return !hooks.start ||
                   hooks.start(hooks.state, *hooks.session, hooks.schedule->modules);
        }
        static void Stop(void* context) noexcept {
            auto& hooks = *static_cast<ModuleHooks*>(context);
            if (hooks.stop) {
                hooks.stop(hooks.state, *hooks.session);
            }
        }
    };
    std::vector<std::unique_ptr<ModuleHooks>> module_hooks;

    class ModuleChange {
    public:
        explicit ModuleChange(SimulationSchedule& schedule)
            : m_schedule(schedule) {
            schedule.changing_modules = true;
        }
        ~ModuleChange() {
            m_schedule.changing_modules = false;
        }
        ModuleChange(const ModuleChange&) = delete;
        ModuleChange& operator=(const ModuleChange&) = delete;

    private:
        SimulationSchedule& m_schedule;
    };

    static SessionModuleResult Refusal(ModuleResult result) {
        switch (result) {
            case ModuleResult::Ok:
                return SessionModuleResult::Ok;
            case ModuleResult::Busy:
                return SessionModuleResult::Busy;
            case ModuleResult::LimitExceeded:
                return SessionModuleResult::LimitExceeded;
            case ModuleResult::DuplicateId:
                return SessionModuleResult::DuplicateModule;
            case ModuleResult::DuplicateService:
                return SessionModuleResult::DuplicateService;
            case ModuleResult::MissingService:
                return SessionModuleResult::MissingService;
            case ModuleResult::MissingModule:
                return SessionModuleResult::MissingModule;
            case ModuleResult::IncompatibleVersion:
                return SessionModuleResult::IncompatibleVersion;
            case ModuleResult::Cycle:
                return SessionModuleResult::Cycle;
            case ModuleResult::StartupFailed:
                return SessionModuleResult::StartFailed;
            case ModuleResult::InUse:
                return SessionModuleResult::MissingDependency;
            case ModuleResult::InvalidIdentifier:
                break;
        }
        return SessionModuleResult::InvalidModule;
    }

    // Borrowed for the current tick. Nested legacy ticks restore the outer values.
    struct TickState {
        GameSession* session = nullptr;
        entt::registry* registry = nullptr;
        std::uint64_t tick = 0;
        int depth = 0;
    };
    TickState current;
    class TickScope {
    public:
        TickScope(SimulationSchedule& schedule, GameSession& session)
            : m_schedule(schedule)
            , m_previous(schedule.current) {
            schedule.current = {&session, &session.m_registry, 0, m_previous.depth + 1};
        }
        ~TickScope() {
            m_schedule.current = m_previous;
        }
        TickScope(const TickScope&) = delete;
        TickScope& operator=(const TickScope&) = delete;

    private:
        SimulationSchedule& m_schedule;
        TickState m_previous;
    };

    std::size_t physics;
    std::size_t activation;
    std::size_t ground;
    std::size_t admission;
    std::size_t field_preparation;
    std::size_t agents;
    std::size_t creatures;
    std::size_t climate;
    std::size_t regional_climate;
    std::size_t fields;
    std::size_t foliage;
    std::size_t growth;
    std::size_t ecology;
    std::size_t wildlife;
    std::size_t behaviour;
    std::size_t early_events;
    std::size_t publication;
    std::size_t late_events;
    std::size_t completion;

    SimulationSchedule() {
        // Each phase preserves the prior serial order. Cross-phase edges name
        // prerequisites shared by every host that selects that phase. The same
        // edges constrain module startup and task execution.
        const auto chain = [&](const char* phase,
                               std::initializer_list<const char*> ids,
                               std::vector<std::string> after = {}) {
            const auto index = phases.size();
            phases.emplace_back(phase);
            for (const auto* id : ids) {
                core_tasks.push_back({id, phase, after});
                if (modules.register_module({id, {id}, after, nullptr, nullptr, nullptr}) !=
                    ModuleResult::Ok) {
                    throw std::logic_error("Invalid simulation module registration");
                }
                after = {id};
            }
            return index;
        };

        physics = chain("HostPhysics", {"host.physics"});
        activation = chain("Activation", {"regions.sync", "regions.schedule"});
        ground = chain("Ground", {"ground.objects"}, {"regions.schedule"});
        admission = chain("Admission",
                          {"creatures.regions", "creatures.admit", "creatures.coarse"},
                          {"regions.schedule"});
        field_preparation = chain("FieldPreparation", {"fields.prepare"}, {"creatures.coarse"});
        agents = chain("Agents",
                       {"agents.animation",
                        "agents.instinct",
                        "agents.perception",
                        "agents.scent",
                        "agents.locomotion"},
                       {"fields.prepare"});
        creatures = chain("Creatures",
                          {"creatures.brain",
                           "creatures.seek_mates",
                           "creatures.steering",
                           "creatures.survival",
                           "creatures.physics",
                           "bodies.step",
                           "creatures.mating"},
                          {"agents.locomotion"});
        // Planning and movement read the previous tick's weather and energy.
        climate = chain("Climate", {"fields.wind", "fields.weather"}, {"creatures.mating"});
        regional_climate = chain("RegionalClimate", {"fields.wind_weather"}, {"creatures.mating"});
        fields = chain("Fields", {"fields.aether", "fields.energy"}, {"creatures.mating"});
        foliage = chain("Foliage", {"foliage.prepare"}, {"fields.energy"});
        growth = chain(
            "Growth", {"plants.irrigation", "plants.soil", "plants.growth"}, {"foliage.prepare"});
        ecology = chain("Ecology",
                        {"ecology.pollination", "ecology.disease", "ecology.crops"},
                        {"plants.growth"});
        wildlife = chain("Wildlife",
                         {"ecology.fire",
                          "ecology.grazing",
                          "ecology.lifespan",
                          "ecology.alarm",
                          "ecology.decay"},
                         {"ecology.crops"});
        behaviour =
            chain("Behaviour",
                  {"agents.circadian", "agents.territory", "agents.packs", "agents.migration"},
                  {"ecology.decay"});
        early_events = chain("LiveEvents", {"events.live"}, {"agents.migration"});
        publication =
            chain("Publication", {"regions.consumers", "foliage.publish"}, {"agents.migration"});
        late_events = chain("PublishedEvents", {"events.published"}, {"foliage.publish"});
        completion = chain("Completion",
                           {"water.regional",
                            "creatures.cleanup",
                            "regions.complete",
                            "fields.publish",
                            "creatures.sync",
                            "traces.advance",
                            "terrain.destruction"},
                           {"foliage.publish"});

        if (scheduler.compile(phases, core_tasks) != ScheduleResult::Ok ||
            modules.startup() != ModuleResult::Ok) {
            throw std::logic_error("Invalid simulation schedule");
        }
    }

    // Phases that run on every tick and dispatch each task by id.
    static bool AcceptsModules(std::string_view phase) {
        constexpr auto accepted = std::to_array<std::string_view>({"Activation",
                                                                   "Admission",
                                                                   "Agents",
                                                                   "Creatures",
                                                                   "Fields",
                                                                   "Growth",
                                                                   "Ecology",
                                                                   "Wildlife",
                                                                   "Behaviour",
                                                                   "Publication",
                                                                   "Completion"});
        return std::find(accepted.begin(), accepted.end(), phase) != accepted.end();
    }

    // Transactional: a refused graph leaves the running one in place.
    ScheduleResult Compile(const std::vector<RegisteredModule>& candidate) {
        auto tasks = core_tasks;
        for (const auto& module : candidate) {
            for (const auto& task : module.tasks) {
                tasks.push_back({task.id, task.phase, task.after});
            }
        }
        for (const auto& module : candidate) {
            for (const auto& task : module.tasks) {
                for (const auto& before : task.before) {
                    const auto target = std::find_if(
                        tasks.begin(), tasks.end(), [&](const auto& t) { return t.id == before; });
                    if (target == tasks.end()) {
                        return ScheduleResult::MissingDependency;
                    }
                    if (std::find(target->after.begin(), target->after.end(), task.id) ==
                        target->after.end()) {
                        target->after.push_back(task.id);
                    }
                }
            }
        }
        return scheduler.compile(phases, tasks);
    }

    bool HasUncapturedModuleTasks() const {
        return std::any_of(session_modules.begin(), session_modules.end(), [](const auto& module) {
            return !module.tasks.empty() && !module.checkpoint;
        });
    }

    struct ModuleTask {
        const RegisteredModule* owner = nullptr;
        const SessionTask* task = nullptr;
    };
    // Publication has already latched the fault. Unwind dispatch without formatting a message.
    struct PlantPublicationFailure {};
    ModuleTask FindModuleTask(std::string_view id) const {
        for (const auto& module : session_modules) {
            for (const auto& task : module.tasks) {
                if (task.id == id) {
                    return {&module, &task};
                }
            }
        }
        return {};
    }

    template<typename Visitor>
    void Run(std::size_t phase, const Visitor& visitor) {
        const auto dispatch = [&](std::string_view id) {
            if (const auto [module, task] = FindModuleTask(id); task) {
                // Mark before dispatch so a throwing writer is covered on the fault exit.
                if (!module->reports_plant_edits)
                    current.session->m_grownTrunks.RequireScan();
                task->run(task->state,
                          {*current.session,
                           *current.registry,
                           current.tick,
                           current.session->m_simulationClock.fixed_dt(),
                           module->owner,
                           current.session->m_numericSeed,
                           modules});
                // Live writers can precede a controller step or a completion consumer.
                // Staged foliage and events have their own common publication barrier.
                if ((phase <= creatures || phase == completion) &&
                    current.session->m_grownTrunks.has_edits() &&
                    !current.session->PublishGrownTrunks())
                    throw PlantPublicationFailure{};
            } else {
                visitor(id);
            }
        };
        if (scheduler.execute(phase, dispatch) != ScheduleResult::Ok) {
            throw std::logic_error("Simulation phase dispatch refused");
        }
    }

    // A boundary produces one value or transfers control to external handlers.
    // Dispatch outside the execution guard so legacy handlers can advance another tick.
    template<typename Action>
    auto Boundary(std::size_t phase, const Action& action) {
        std::size_t visits = 0;
        Run(phase, [&](std::string_view) { ++visits; });
        if (visits != 1) {
            throw std::logic_error("Expected one simulation boundary task");
        }
        return action();
    }

    static void SpreadFire(GameSession& session,
                           entt::registry& foliage_registry,
                           std::uint64_t current_tick,
                           const Vec2& windXZ,
                           const RegionConsumerGate& foliage_gate,
                           const luminumbra::ai::CreatureTickAdmission* creature_admission,
                           bool elapsed_consumers) {
        namespace Comp = Components;
        std::vector<luminumbra::sim::FireIgnitionSource> weather_ignitions;
        if (session.m_weatherSystem) {
            for (const Systems::StrikeEvent& strike : session.m_weatherSystem->StrikesThisTick()) {
                weather_ignitions.push_back({
                    glm::vec2(strike.world_x, strike.world_z),
                    3.0f + strike.magnitude * 5.0f,
                    std::max(0.25f, strike.magnitude),
                });
            }
        }
        if (elapsed_consumers) {
            const auto admission_for = [&](entt::entity entity) {
                if (creature_admission &&
                    foliage_registry.all_of<Comp::CreatureComponent>(entity)) {
                    return RegionConsumerGate::Admission{creature_admission->Allows(entity),
                                                         creature_admission->ElapsedTicks(entity)};
                }
                return foliage_gate.AdmissionFor(entity);
            };
            if (luminumbra::sim::FireParticipantsIdentified(foliage_registry)) {
                luminumbra::sim::RunFireSpreadOnTick<true, true>(foliage_registry,
                                                                 current_tick,
                                                                 windXZ,
                                                                 weather_ignitions,
                                                                 foliage_gate,
                                                                 admission_for);
                return;
            }
            luminumbra::sim::RunFireSpreadOnTick<false, true>(foliage_registry,
                                                              current_tick,
                                                              windXZ,
                                                              weather_ignitions,
                                                              foliage_gate,
                                                              admission_for);
        } else {
            luminumbra::sim::RunFireSpreadOnTick(
                foliage_registry, current_tick, windXZ, weather_ignitions, foliage_gate);
        }
    }
};

ExecutionTrace* GameSession::FoliageStep::CropTrace(GameSession& session) {
    return &session.m_simulationSchedule->crop_trace;
}

std::uint64_t GameSession::GetSimulationScheduleTraceHash() const {
    return m_simulationSchedule->scheduler.execution_trace_hash();
}

std::uint64_t GameSession::GetEcologyScheduleTraceHash() const {
    return m_simulationSchedule->ecology_trace.hash();
}

std::uint64_t GameSession::GetCropScheduleTraceHash() const {
    return m_simulationSchedule->crop_trace.hash();
}

SessionModuleResult GameSession::RegisterModule(std::string_view owner, SessionModule module) {
    using Result = SessionModuleResult;
    auto& schedule = *m_simulationSchedule;
    if (schedule.current.depth != 0 || schedule.changing_modules ||
        m_simulationCommands.InCallback()) {
        return Result::Busy;
    }
    if (owner.size() > Commands::Registry::MaxModuleName || !IsScheduleIdentifier(owner) ||
        (module.tasks.empty() && module.commands.empty() && module.provides.empty() &&
         !module.start && !module.stop && !module.checkpoint && module.components.empty())) {
        return Result::InvalidModule;
    }
    if (const auto& codec = module.checkpoint;
        codec &&
        (codec->version == 0 || codec->max_bytes == 0 ||
         codec->max_bytes > SessionModuleState::kMaxBytes || !codec->capture || !codec->restore)) {
        return Result::InvalidModule;
    }
    auto candidate = schedule.session_modules;
    if (std::ranges::find(candidate, owner, &SimulationSchedule::RegisteredModule::owner) !=
        candidate.end()) {
        return Result::DuplicateModule;
    }
    for (const auto& task : module.tasks) {
        if (!task.run) {
            return Result::InvalidTask;
        }
        if (!SimulationSchedule::AcceptsModules(task.phase)) {
            return Result::UnknownPhase;
        }
    }
    auto components = schedule.components;
    switch (components.Add(module.components)) {
        case ComponentResult::Ok:
            break;
        case ComponentResult::Invalid:
            return Result::InvalidComponent;
        case ComponentResult::Duplicate:
            return Result::DuplicateComponent;
        case ComponentResult::LimitExceeded:
            return Result::LimitExceeded;
    }
    const bool packages =
        module.content_digest != 0 || std::ranges::any_of(candidate, [](const auto& registered) {
            return registered.content_digest != 0;
        });
    if (packages && components.FirstUnsized() != nullptr) {
        return Result::InvalidComponent;
    }
    std::vector<std::string> component_ids;
    for (const auto& codec : module.components)
        component_ids.push_back(codec.id);
    candidate.push_back({std::string(owner),
                         std::move(module.tasks),
                         module.checkpoint,
                         std::move(component_ids),
                         module.content_digest,
                         module.reports_plant_edits,
                         module.state,
                         module.grown_changed});
    // Commands first: removing them cannot fail, so a refused graph is easy to undo.
    if (!module.commands.empty() &&
        !m_simulationCommands.RegisterForModule(owner, module.commands)) {
        return Result::InvalidCommand;
    }
    const auto compiled = schedule.Compile(candidate);
    if (compiled == ScheduleResult::Ok) {
        // The start hook runs last, so nothing after it can refuse.
        auto hooks =
            std::make_unique<SimulationSchedule::ModuleHooks>(SimulationSchedule::ModuleHooks{
                std::string(owner), &schedule, this, module.state, module.start, module.stop});
        schedule.module_hooks.reserve(schedule.module_hooks.size() + 1);
        SimulationSchedule::ModuleChange change(schedule);
        const auto attached = schedule.modules.attach({std::string(owner),
                                                       std::move(module.provides),
                                                       std::move(module.requires_services),
                                                       &SimulationSchedule::ModuleHooks::Start,
                                                       &SimulationSchedule::ModuleHooks::Stop,
                                                       hooks.get(),
                                                       module.version,
                                                       std::move(module.requires_modules)});
        if (attached == ModuleResult::Ok) {
            schedule.module_hooks.push_back(std::move(hooks));
            schedule.session_modules = std::move(candidate);
            schedule.components = std::move(components);
            return Result::Ok;
        }
        // The running graph compiled before, so it compiles again.
        static_cast<void>(schedule.Compile(schedule.session_modules));
        m_simulationCommands.UnregisterModule(owner);
        return SimulationSchedule::Refusal(attached);
    }
    m_simulationCommands.UnregisterModule(owner);
    switch (compiled) {
        case ScheduleResult::Busy:
            return Result::Busy;
        case ScheduleResult::LimitExceeded:
            return Result::LimitExceeded;
        case ScheduleResult::DuplicateId:
            return Result::DuplicateTask;
        case ScheduleResult::UnknownPhase:
            return Result::UnknownPhase;
        case ScheduleResult::MissingDependency:
            return Result::MissingDependency;
        case ScheduleResult::LaterPhaseDependency:
            return Result::LaterPhaseDependency;
        case ScheduleResult::Cycle:
            return Result::Cycle;
        case ScheduleResult::Ok:
        case ScheduleResult::InvalidIdentifier:
            break;
    }
    return Result::InvalidTask;
}

SessionModuleResult GameSession::UnregisterModule(std::string_view owner) {
    auto& schedule = *m_simulationSchedule;
    if (schedule.current.depth != 0 || schedule.changing_modules ||
        m_simulationCommands.InCallback()) {
        return SessionModuleResult::Busy;
    }
    auto candidate = schedule.session_modules;
    const auto found =
        std::ranges::find(candidate, owner, &SimulationSchedule::RegisteredModule::owner);
    if (found == candidate.end()) {
        return SessionModuleResult::Ok;
    }
    const auto component_ids = found->components;
    // A background save or world preparation can still validate with these codecs.
    if (std::ranges::any_of(component_ids,
                            [&](const auto& id) { return schedule.components.InUse(id); }))
        return SessionModuleResult::Busy;
    candidate.erase(found);
    // Removing tasks can only break an edge that another module declared.
    if (schedule.Compile(candidate) != ScheduleResult::Ok) {
        return SessionModuleResult::MissingDependency;
    }
    SimulationSchedule::ModuleChange change(schedule);
    if (const auto detached = schedule.modules.detach(owner); detached != ModuleResult::Ok) {
        static_cast<void>(schedule.Compile(schedule.session_modules));
        return SimulationSchedule::Refusal(detached);
    }
    schedule.session_modules = std::move(candidate);
    for (const auto& id : component_ids)
        schedule.components.Remove(id);
    m_simulationCommands.UnregisterModule(owner);
    // Both sides are strings here; "owner" is JSON elsewhere. json-string-view: exempt
    std::erase_if(schedule.module_hooks, [&](const auto& hooks) { return hooks->owner == owner; });
    return SessionModuleResult::Ok;
}

std::vector<luminumbra::mods::PackageIdentity> GameSession::PackageIdentities() const {
    std::vector<luminumbra::mods::PackageIdentity> packages;
    for (const auto& module : m_simulationSchedule->session_modules) {
        if (module.content_digest != 0)
            packages.push_back({module.owner, module.content_digest});
    }
    return packages;
}

const ComponentRegistry& GameSession::RegisteredComponents() const {
    return m_simulationSchedule->components;
}

Commands::Result GameSession::SubmitCommand(std::string_view line, Commands::Context context) {
    if (m_regionFault) {
        return {Commands::Status::Unavailable, "Simulation stopped after a fault"};
    }
    if (m_simulationSchedule->current.depth == 0 &&
        m_simulationCommands.CompletedTick() != m_simulationClock.tick_count()) {
        // The world was loaded or restored since the last tick.
        RestartCommandTicks();
    }
    // A solo console or shortcut acts for the local avatar. Shared actions carry
    // their actor explicitly so a delayed command cannot switch to another player.
    if (!context.actor && context.authority == Commands::Authority::Authoritative &&
        (!m_continuationOptions.body_plan || context.entry != Commands::EntryPoint::Headless)) {
        for (const auto& participant : m_bodyParticipants) {
            if (participant.key.kind != body::BodyKind::Avatar)
                continue;
            if (context.actor) {
                context.actor = 0;
                break;
            }
            context.actor = participant.key.id;
        }
    }
    if (context.actor && BodyIsDown(World::SessionBodyKey(context.actor))) {
        return {Commands::Status::Unavailable, "The player cannot act"};
    }
    return m_simulationCommands.Submit(line, context);
}

std::vector<Commands::HistoryEntry> GameSession::TakeCommandResults() {
    std::vector<Commands::HistoryEntry> results(std::make_move_iterator(m_commandResults.begin()),
                                                std::make_move_iterator(m_commandResults.end()));
    m_commandResults.clear();
    return results;
}

void GameSession::StoreCommandResults(Commands::TickResults results) {
    constexpr std::size_t kRetained = 256;
    for (auto& entry : results.entries) {
        if (m_commandResults.size() == kRetained) {
            m_commandResults.pop_front();
        }
        m_commandResults.push_back(std::move(entry));
    }
}

void GameSession::RestartCommandTicks() {
    StoreCommandResults(m_simulationCommands.RestartTicks(m_simulationClock.tick_count()));
}

void GameSession::ApplyQueuedCommands(std::uint64_t tick) {
    if (m_simulationCommands.CompletedTick() + 1 != tick) {
        // A nested legacy tick runs ahead of its outer batch. The queue belongs to the
        // outer batch, which reaches the promised tick next.
        if (m_simulationSchedule->current.depth > 1) {
            return;
        }
        StoreCommandResults(m_simulationCommands.RestartTicks(tick - 1));
    }
    StoreCommandResults(m_simulationCommands.ApplyTick(tick, [this](std::uint64_t actor) {
        const auto key = World::SessionBodyKey(actor);
        return FindBodyParticipant(key) && !BodyIsDown(key);
    }));
}

struct GameSession::SaveCompletion {
    std::function<void()> acknowledge;
    std::vector<ChunkID> dirty_ids;
};

struct GameSession::PendingAutosave {
    struct Result {
        bool success = false;
        WorldStateSaveReport report{};
    };

    SaveCompletion completion;
    bool previously_paused = false;
    std::future<Result> writer;
};

GameSession::GameSession()
    : GameSession(AuthorityProfileOptions{.regional_water = true,
                                          .simulation_host_integration = true,
                                          .elapsed_consumers = true},
                  AuthorityProfileTag{}) {
    static_assert(
        luminumbra::core::SimulationIdentityValues::kRegionalActivationAuthorityRulesRevision == 9);
}

// The public test-only opt-in constructor is deliberately NOT defined in src/
// (see GameSession.h); its only definition is the test seam source.
std::vector<std::uint64_t> LivingEntities(const GameSession& session) {
    std::vector<std::uint64_t> entities;
    for (const auto& [entity, identity] :
         session.GetRegistry().view<const Components::SimulationIdentityComponent>().each()) {
        entities.push_back(identity.id);
    }
    for (const auto& [id, object] : session.GetGroundObjects().objects()) {
        entities.push_back(id);
    }
    std::ranges::sort(entities);
    return entities;
}

GameSession::GameSession(const AuthorityProfileOptions& authority_profile,
                         AuthorityProfileTag /*tag*/)
    : m_authorityProfile(authority_profile)
    , m_simulationSchedule(std::make_unique<SimulationSchedule>()) {
    m_simulationCommands.SealForTicks();
    m_destruction.set_carve_hook([this](const Systems::CarveRequest& request) {
        const Vec3 centre(static_cast<float>(request.center_mm[0]) * 0.001f,
                          static_cast<float>(request.center_mm[1]) * 0.001f,
                          static_cast<float>(request.center_mm[2]) * 0.001f);
        const float radius = static_cast<float>(request.radius_mm) * 0.001f;
        return EditTerrain(centre, radius, false);
    });
    m_simulationEventBus.set_durable(m_activeRegionsEnabled);
    // PlantTag is the common admission point for farming, scenario and scatter
    // factories. Restores and staged births already carry their issued identity.
    m_registry.ctx().emplace<luminumbra::foliage::PlantIdentitySource>(&m_activeRegionLedger);
    m_registry.ctx().emplace<luminumbra::foliage::FarmingController>();
    m_registry.on_construct<Components::PlantTag>().connect<&GameSession::AssignPlantIdentity>(
        *this);
    m_scriptState = std::make_unique<Luminumbra::scripting::LuaState>();
    m_registry.on_destroy<Luminumbra::Components::CreaturePhysicsComponent>()
        .connect<&RemoveCreatureAvatar>(*this);
    m_registry.on_destroy<Components::SimulationIdentityComponent>()
        .connect<&SimulationSchedule::ForgetEntity>(*m_simulationSchedule);
}

GameSession::GameSession(const OwnerContinuationOptions& options)
    : GameSession() {
    m_continuationOptions = options;
    if (options.body_plan) {
        auto copy = std::make_shared<body::ContinuationPlan>(*options.body_plan);
        if (copy->profile)
            copy->profile = std::make_shared<const body::BodyProfile>(*copy->profile);
        m_continuationOptions.body_plan = std::move(copy);
    }
}

GameSession::~GameSession() {
    DrainAutosave();
    {
        // Modules may use the world, so their stop hooks run before any of it goes away.
        SimulationSchedule::ModuleChange change(*m_simulationSchedule);
        m_simulationSchedule->modules.shutdown();
    }
    // A stopped module can already have released its component values.
    m_registry.on_destroy<Components::SimulationIdentityComponent>()
        .disconnect<&SimulationSchedule::ForgetEntity>(*m_simulationSchedule);
    m_registry.ctx().erase<luminumbra::foliage::FarmingReplayGate>();
    DisableFarWorldAuthorityProducer();
    m_regionalEnergyStep.reset();
    m_foliageStep.reset();
    // Jobs can read world, water, weather and physics. Drain before member destruction.
    if (m_worldSystem)
        m_worldSystem->quiesce_streaming_jobs_for_save();
    m_grownTrunks.RequireScan(); // Discard teardown notifications.
    // Component destructors and destruction signals borrow world and physics services.
    m_registry.clear();
    m_registry.on_destroy<Luminumbra::Components::CreaturePhysicsComponent>()
        .disconnect<&RemoveCreatureAvatar>(*this);
    if (m_physicsSystem)
        m_physicsSystem->set_world_system(nullptr);
    if (m_worldSystem)
        m_worldSystem->release_session_services(Systems::SHIELD_WorldSystem::SessionServicesKey{});
    m_drinkingPlaces.reset();
    m_worldSystem.reset();
}

void GameSession::ResetBodyRoster() {
    m_bodyView.reset();
    m_bodyViewOwners.clear();
    m_bodyParticipants.clear();
    m_bodyRoster = {};
    m_bodyCustody.clear();
    ClearHandRequests();
    m_strikes.clear();
    m_bodyCombat = {};
    m_combatLog.clear();
    m_lastBodyStep = {};
    m_loggedRefusal = {};
    m_loggedIsolations.clear();
    m_bodyTrace = {};
}

luminumbra::foliage::FarmingController& GameSession::GetFarmingController() {
    return m_registry.ctx().get<luminumbra::foliage::FarmingController>();
}

void GameSession::ResetWorldSystems() {
    DrainAutosave();
    ResetBodyRoster();
    DisableFarWorldAuthorityProducer();
    m_regionalEnergyStep.reset();
    m_registry.ctx().erase<luminumbra::foliage::FarmingReplayGate>();
    m_foliageStep.reset();
    m_plantTerrainCache.reset();
    m_worldUsable = false;
    GetFarmingController() = {};
    m_hadFarmingInventory = false;
    if (m_worldSystem)
        m_worldSystem->quiesce_streaming_jobs_for_save();
    m_grownTrunks.Reset();
    m_plantScanShared = false;
    m_registry.clear();
    m_destruction.reset_world();
    // Keep dependencies alive through the world's final service fence.
    if (m_physicsSystem)
        m_physicsSystem->set_world_system(nullptr);
    if (m_worldSystem)
        m_worldSystem->release_session_services(Systems::SHIELD_WorldSystem::SessionServicesKey{});
    ++m_worldRevision;
    m_drinkingPlaces.reset();
    m_worldSystem.reset();
    m_physicsSystem.reset();
    m_waterSystem.reset();
    m_restoredOwnerContinuation.reset();
    m_ownerStreamTick = 0;
    m_ownerAnchorSet = false;
    m_soilGrid.reset();
    m_irrigationGrid.reset();
    m_simulationClock.reset();
    RestartCommandTicks();
    m_simBudgetTelemetry.Clear();
    m_worldClock = WorldClock{};
    m_renderCalendar.reset();
    ReplaceActiveRegionLedger(ActiveRegionLedger(m_regionSchedulerConfig));
    m_groundObjects.clear();
    m_fieldPages.clear();
    m_traceField.clear();
    m_exploredAreas.clear();
    m_discoveredPlaces.clear();
    m_placeSearch.clear();
    ClearTraceObserverState();
    m_scentCandidate.reset();
    m_regionalFieldView = nullptr;
    m_scentRecenterPending = false;
    m_regionalFieldsBound = false;
    m_regionSchedule = {};
    m_replicatedSimulationAnchors.reset();
    m_regionWork.clear();
    m_regionCompletedWork.clear();
    m_regionFault.reset();
    m_regionInputRejections = {};
    m_regionDurableDirectory.clear();
    m_regionRequiresIndex = false;
    m_simulationEventBus.clear();
    m_lastLoadedChunkCount = 0;
    m_restoredWorldSnapshot = false;
    m_preparedInitialChunks.reset();
    m_lastSaveTick = -1;
    m_autosaveDeferred = false;
    m_lastSaveMs = 0.0;
    m_saveFailures = 0;
    m_lastSaveFailureTick = -1;
}

// The preset dependency snapshot captures the per-world species table at create/load.
// DETERMINISM: CreatureSpeciesRegistry::LoadFromDirectory sorts the *.json entries by
// filename before parsing, so the table is a pure function of the files' CONTENT — never of
// filesystem iteration order. A missing/empty directory yields an EMPTY table, and every
// per-species behaviour block (IAUS "brain" overrides, "genome_ranges") defaults to the
// compiled constants. The creature brain and reproduction systems consume the resolved entry;
// absent or defaults-matching JSON remains byte-identical to compiled behaviour.
// the deterministic weather-EVENT schedule read. Explicit OFF
// always returns Clear/0 — byte-identical for every existing consumer; ON resolves
// WeatherEventAt(tick, worldSeed + 25) (the seed-offset registry slot the backlog
// defines). Pure function — no state, no RNG, no wall-clock.
luminumbra::sim::WeatherEventState GameSession::CurrentWeatherEvent() const {
    if (!m_weatherEventsEnabled) {
        return luminumbra::sim::WeatherEventState{};
    }
    const std::uint64_t seed = static_cast<std::uint64_t>(m_numericSeed) + 25ull;
    return luminumbra::sim::WeatherEventAt(GetSimulationTickCount(), seed);
}

//  ( == ): wire the weather system into the water solver's
// per-cell rain when the owner opted in (sim.hydrology_weather -> SetWeatherRainEnabled).
// Called from BOTH CreateWorld and LoadWorld after the systems exist. Explicit OFF
// leaves the water solver's weather pointer null — byte-identical to pre-.
void GameSession::ApplyWeatherRainWiring() {
    if (!m_worldSystem) {
        return;
    }
    if (m_weatherRainEnabled && m_weatherSystem) {
        m_worldSystem->SetWaterWeatherRain(m_weatherSystem.get(), m_weatherRainScaleMm);
        LUMINUMBRA_CORE_INFO("Weather-driven rain WIRED (scale {} mm/tick at full precipitation)",
                             m_weatherRainScaleMm);
    } else {
        m_worldSystem->SetWaterWeatherRain(nullptr, 0);
    }
}

// Apply the same simulation gates and tuning before client/server world boot.
void GameSession::ApplySystemConfig(const luminumbra::core::SystemConfig& config) {
    m_appliedSystemConfig = config;
    SetEcologyTuning(luminumbra::ai::ResolveEcologyTuning(config));
    SetWeatherRainEnabled(config.enabled(luminumbra::core::SysKey::SimHydrologyWeather));
    SetActiveRegionsEnabled(config.enabled(luminumbra::core::SysKey::SimActiveRegions));
    SetWaterHighResEnabled(config.enabled(luminumbra::core::SysKey::SimWaterHighRes));
    SetWeatherEventsEnabled(config.enabled(luminumbra::core::SysKey::SimWeatherEvents));
    SetAetherStateEnabled(config.enabled(luminumbra::core::SysKey::SimAetherState));
    SetWildlifeFoliageTuning(luminumbra::ai::ResolveWildlifeFoliageTuning(config));
    SetThirstTuning(luminumbra::ai::ResolveThirstTuning(config));
    SetScavengingTuning(luminumbra::ai::ResolveScavengingTuning(config));
    SetForagingTuning(luminumbra::ai::ResolveForagingTuning(config));
    // ReproductionTuning also carries the fixed species-capacity and lifespan defaults;
    // retain the existing config identity slots and save format.
    SetReproductionTuning(luminumbra::ai::ResolveReproductionTuning(config));
    SetCircadianAmplitude(luminumbra::ai::ResolveCircadianAmplitude(config));
    SetPlantMutationRate(luminumbra::ai::ResolvePlantMutationRate(config));
}

bool GameSession::SetGamePackage(const GamePackage& package, std::string& error) {
    if (m_worldSystem) {
        error = "A game package must be registered before a world is open.";
        return false;
    }
    if (!package.config.empty()) {
        auto config = m_appliedSystemConfig;
        if (!config.ApplyGamePackage(package.config, error))
            return false;
        ApplySystemConfig(config);
    }
    m_contentRoots = package.content_roots;
    error.clear();
    return true;
}

void GameSession::SetReproductionTuning(const luminumbra::ai::ReproductionTuning& tuning) {
    constexpr luminumbra::ai::ReproductionTuning defaults;
    if (tuning.species_capacity != defaults.species_capacity ||
        tuning.lifespan_ticks != defaults.lifespan_ticks) {
        throw std::invalid_argument("Session reproduction capacity/lifespan overrides require "
                                    "a versioned config identity");
    }
    m_reproductionTuning = tuning;
}

std::map<std::string, bool> GameSession::EffectiveSimulationGates() const {
    auto gates = m_appliedSystemConfig.SimulationGates();
    gates["active_regions"] = m_activeRegionsEnabled;
    gates["aether_state"] = m_aetherStateEnabled;
    gates["water_high_res"] = m_waterHighResEnabled;
    gates["hydrology_weather"] = m_weatherRainEnabled;
    gates["weather_events"] = m_weatherEventsEnabled;
    return gates;
}

std::string GameSession::SystemConfigIdentity() const {
    return SystemConfigIdentity(GetRenderCalendar());
}

std::string GameSession::LegacyRevision3SystemConfigIdentity() const {
    if (m_weatherSchedule)
        return SystemConfigIdentity();
    return EffectiveIdentityValues().ComputeLegacyRevision3Identity();
}

bool GameSession::SetWeatherSchedule(const Systems::WeatherSchedule& schedule) {
    if (m_worldSystem || !schedule.valid())
        return false;
    m_weatherSchedule = std::make_shared<const Systems::WeatherSchedule>(schedule);
    return true;
}

std::string GameSession::SystemConfigIdentity(const WorldCalendar& calendar) const {
    auto values = EffectiveIdentityValues();
    values.day_length_ticks = calendar.dayLengthTicks;
    values.days_per_year = calendar.daysPerYear;
    values.daylight_numerator = calendar.daylightNumerator;
    values.daylight_denominator = calendar.daylightDenominator;
    values.lunar_cycle_days = calendar.lunarCycleDays;
    const auto identity = values.ComputeIdentity();
    return m_weatherSchedule
               ? std::string(Systems::WeatherSchedule::kIdentityPrefix) +
                     Persistence::StableChecksum(identity + m_weatherSchedule->canonical_bytes())
               : identity;
}

luminumbra::core::SimulationIdentityValues GameSession::EffectiveIdentityValues() const {
    using luminumbra::core::SysKey;
    using luminumbra::core::SysParam;
    luminumbra::core::SimulationIdentityValues values;
    values.finite_hydrology_enabled = m_finiteHydrologyEnabled;
    values.weather_rain_scale_mm = m_weatherRainScaleMm;
    const auto& scheduler = m_activeRegionLedger.config();
    values.region_work_limit = scheduler.work_limit;
    values.region_hold_ticks = scheduler.hold_ticks;
    values.region_reduced_shift = scheduler.reduced_shift;
    // Tuning-only gates resolve to values in ApplySystemConfig; their flags are
    // normalized to true. Erosion has no session gate. Preserve the canonical slots.
    values.enabled[static_cast<std::size_t>(SysKey::SimHydrologyWeather)] = m_weatherRainEnabled;
    values.enabled[static_cast<std::size_t>(SysKey::SimWeatherEvents)] = m_weatherEventsEnabled;
    values.enabled[static_cast<std::size_t>(SysKey::SimAetherState)] = m_aetherStateEnabled;
    values.enabled[static_cast<std::size_t>(SysKey::SimWaterHighRes)] = m_waterHighResEnabled;
    values.enabled[static_cast<std::size_t>(SysKey::SimActiveRegions)] = m_activeRegionsEnabled;
    values.scalars[static_cast<std::size_t>(SysParam::PlantMutationRate)] = m_plantMutationRate;
    values.scalars[static_cast<std::size_t>(SysParam::EcoEnergyDrain)] =
        m_ecologyTuning.energy_drain_per_second;
    values.scalars[static_cast<std::size_t>(SysParam::EcoEnergyRestRecover)] =
        m_ecologyTuning.energy_rest_recover;
    values.scalars[static_cast<std::size_t>(SysParam::EcoEnergySleepRecover)] =
        m_ecologyTuning.energy_sleep_recover;
    values.scalars[static_cast<std::size_t>(SysParam::EcoPredatorHungerGrowth)] =
        m_ecologyTuning.predator_hunger_growth_per_second;
    values.scalars[static_cast<std::size_t>(SysParam::EcoHungerGrowth)] =
        m_ecologyTuning.hunger_growth_per_second;
    values.scalars[static_cast<std::size_t>(SysParam::EcoHungerGrazeSate)] =
        m_ecologyTuning.hunger_graze_sate;
    values.scalars[static_cast<std::size_t>(SysParam::EcoStaminaRestRecover)] =
        m_ecologyTuning.stamina_rest_recover;
    values.scalars[static_cast<std::size_t>(SysParam::EcoStaminaMoveDrain)] =
        m_ecologyTuning.stamina_move_drain;
    values.scalars[static_cast<std::size_t>(SysParam::EcoHerdWeight)] = m_ecologyTuning.herd_weight;
    values.scalars[static_cast<std::size_t>(SysParam::EcoAlignmentWeight)] =
        m_ecologyTuning.alignment_weight;
    values.scalars[static_cast<std::size_t>(SysParam::EcoCatchRadius)] =
        m_ecologyTuning.catch_radius;
    values.scalars[static_cast<std::size_t>(SysParam::EcoCatchSatiation)] =
        m_ecologyTuning.catch_satiation;
    values.scalars[static_cast<std::size_t>(SysParam::EcoFlockNeighborRadius)] =
        m_ecologyTuning.flock_neighbor_radius;
    values.scalars[static_cast<std::size_t>(SysParam::EcoFlockSeparationRadius)] =
        m_ecologyTuning.flock_separation_radius;
    values.scalars[static_cast<std::size_t>(SysParam::EcoFlockCohesionWeight)] =
        m_ecologyTuning.flock_cohesion_weight;
    values.scalars[static_cast<std::size_t>(SysParam::EcoFlockSeparationWeight)] =
        m_ecologyTuning.flock_separation_weight;
    values.scalars[static_cast<std::size_t>(SysParam::WfGrazeRadius)] =
        m_wildlifeFoliageTuning.graze_radius;
    values.scalars[static_cast<std::size_t>(SysParam::WfGrazePerCreature)] =
        m_wildlifeFoliageTuning.graze_per_creature;
    values.scalars[static_cast<std::size_t>(SysParam::WfRegrowPerTick)] =
        m_wildlifeFoliageTuning.regrow_per_tick;
    values.scalars[static_cast<std::size_t>(SysParam::WfFeedPerGraze)] =
        m_wildlifeFoliageTuning.feed_per_graze;
    values.scalars[static_cast<std::size_t>(SysParam::ThirstRiseRate)] = m_thirstTuning.rise_rate;
    values.scalars[static_cast<std::size_t>(SysParam::ThirstDrinkRate)] = m_thirstTuning.drink_rate;
    values.scalars[static_cast<std::size_t>(SysParam::ThirstSeekThreshold)] =
        m_thirstTuning.seek_threshold;
    values.scalars[static_cast<std::size_t>(SysParam::ScavHungerThreshold)] =
        m_scavengingTuning.hunger_threshold;
    values.scalars[static_cast<std::size_t>(SysParam::ScavFeedRadius)] =
        m_scavengingTuning.feed_radius;
    values.scalars[static_cast<std::size_t>(SysParam::ScavFeedRate)] = m_scavengingTuning.feed_rate;
    values.scalars[static_cast<std::size_t>(SysParam::ReproMaturityTicks)] =
        m_reproductionTuning.maturity_ticks;
    values.scalars[static_cast<std::size_t>(SysParam::ReproCooldownTicks)] =
        m_reproductionTuning.cooldown_ticks;
    values.scalars[static_cast<std::size_t>(SysParam::ReproHealthyStamina)] =
        m_reproductionTuning.healthy_stamina;
    values.scalars[static_cast<std::size_t>(SysParam::ReproMateSeekRadius)] =
        m_reproductionTuning.mate_seek_radius;
    values.scalars[static_cast<std::size_t>(SysParam::ReproCourtshipRadius)] =
        m_reproductionTuning.courtship_radius;
    values.scalars[static_cast<std::size_t>(SysParam::ReproCourtshipTicks)] =
        m_reproductionTuning.courtship_ticks;
    values.scalars[static_cast<std::size_t>(SysParam::ReproSpawnRadius)] =
        m_reproductionTuning.spawn_radius;
    values.scalars[static_cast<std::size_t>(SysParam::ReproLifespanMinTicks)] =
        m_reproductionTuning.lifespan_min_ticks;
    values.scalars[static_cast<std::size_t>(SysParam::ReproLifespanMaxTicks)] =
        m_reproductionTuning.lifespan_max_ticks;
    values.scalars[static_cast<std::size_t>(SysParam::ReproOldAgePercent)] =
        m_reproductionTuning.old_age_percent;
    values.scalars[static_cast<std::size_t>(SysParam::ForagingDeposit)] = m_foragingTuning.deposit;
    values.scalars[static_cast<std::size_t>(SysParam::ForagingTrailWeight)] =
        m_foragingTuning.trail_weight;
    values.scalars[static_cast<std::size_t>(SysParam::ForagingGoalWeight)] =
        m_foragingTuning.goal_weight;
    values.scalars[static_cast<std::size_t>(SysParam::CircadianAmplitude)] = m_circadianAmplitude;
    return values;
}

// apply the session water-sim resolution when the owner opted in
// (sim.water_high_res -> SetWaterHighResEnabled). Called from BOTH CreateWorld and
// LoadWorld immediately after the water system is constructed and linked — before its
// first update, because the uniform hashed grid resolution can never change mid-run.
// Explicit OFF actively selects Medium; the shipping default selects High.
void GameSession::ApplyWaterResolutionWiring() {
    if (!m_worldSystem) {
        return;
    }
    m_waterSystem->SetRegionalScheduling(RegionalWaterEnabled());
    m_worldSystem->SetWaterSimResolution(static_cast<int>(m_waterHighResEnabled
                                                              ? Systems::WaterDetailLevel::High
                                                              : Systems::WaterDetailLevel::Medium));
    LUMINUMBRA_CORE_INFO("Water resolution wired: {}", m_waterHighResEnabled ? "High" : "Medium");
}

namespace {

// Captures this tick's creature admission before any movement, reusing the cache in the
// registry context. Returns null when active regions are off, so every creature runs.
luminumbra::ai::CreatureTickAdmission*
CaptureCreatureTickAdmission(entt::registry& registry,
                             bool active_regions_enabled,
                             const RegionConsumerGate& gate,
                             const ActiveRegionLedger* ledger) {
    if (!active_regions_enabled) {
        return nullptr;
    }
    auto& admission = registry.ctx().emplace<luminumbra::ai::CreatureTickAdmission>();
    admission.Capture(registry, gate, ledger);
    return &admission;
}

} // namespace

// Regional water runs after the tick's events and before its completed work is published.
namespace {
std::uint64_t CompletedUnits(std::span<const RegionWork> completed,
                             std::uint64_t RegionWork::*units) {
    std::uint64_t total = 0;
    for (const auto& work : completed)
        total += work.*units;
    return total;
}
} // namespace

void GameSession::UpdateRegionalWaterFromSimulation() {
    if (RegionalWaterEnabled() && m_waterSystem) {
        const auto anchors = RegionalWaterAnchors(m_replicatedSimulationAnchors,
                                                  m_activeRegionLedger.local_anchor());
        const auto update = [&] {
            m_waterSystem->UpdateRegionalFromSimulation(
                m_registry, anchors, m_activeRegionLedger, m_regionSchedule, m_regionCompletedWork);
        };
        m_simBudgetTelemetry.MeasureRegion(
            luminumbra::simulation::SimRegionStage::RegionalWater,
            m_regionSchedule.tick,
            update,
            [&] { return CompletedUnits(m_regionCompletedWork, &RegionWork::water_cells); });
    }
}

namespace {
template<typename Fn>
void MeasureTickSlot(SimulationTickTiming* timing,
                     double SimulationTickTiming::*slot,
                     const Fn& run) {
    if (!timing) {
        run();
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    run();
    timing->*slot +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

template<typename Fn>
void MeasureTickSlotIf(bool enabled,
                       SimulationTickTiming* timing,
                       double SimulationTickTiming::*slot,
                       const Fn& run) {
    if (enabled)
        MeasureTickSlot(timing, slot, run);
}

float SampleStimulusAetherLevel(const luminumbra::fields::EnergyFieldState* energy_field_state,
                                const Systems::AetherFieldSystem* aether_field_system,
                                const Vec3& sample_position,
                                float fallback) {
    if (energy_field_state) {
        const int stim_cell_x =
            static_cast<int>(std::floor(sample_position.x / Systems::kAetherCellSizeM));
        const int stim_cell_z =
            static_cast<int>(std::floor(sample_position.z / Systems::kAetherCellSizeM));
        return static_cast<float>(energy_field_state->at_cell(stim_cell_x, stim_cell_z)) /
               static_cast<float>(luminumbra::fields::kEnergyRawPerUnit);
    }
    if (aether_field_system) {
        return aether_field_system->SampleAether(sample_position);
    }
    return fallback;
}
} // namespace

void GameSession::RunAgentStages(std::uint64_t current_tick,
                                 luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                                 const luminumbra::ai::CreatureTickAdmission* creature_admission,
                                 FieldPageState* field_candidate) {
    using Stage = luminumbra::simulation::SimBudgetStage;
    auto& schedule = *m_simulationSchedule;
    namespace Comp = Luminumbra::Components;
    bool scent_active = false;
    schedule.Run(schedule.agents, [&](std::string_view id) {
        if (id == "agents.animation") {
            budget.Next(Stage::Animation, [&] {
                return SimParticipantCount<luminumbra::animation::AnimationPlayerComponent>(
                    m_registry);
            });
            luminumbra::animation::SamplePosesOnTick(
                m_registry, m_simulationClock.fixed_dt(), creature_admission);
        } else if (id == "agents.instinct") {
            budget.Next(Stage::Instinct, [&] {
                return SimParticipantCount<Comp::InstinctAgentComponent, Comp::NeedsComponent>(
                    m_registry);
            });
            // Subscribed agents observe weather and energy from the preceding tick.
            if (m_registry.view<const Luminumbra::Components::StimulusSubscriptionComponent>()
                    .empty()) {
                luminumbra::ai::RunInstinctSystemOnTick(
                    m_registry, current_tick, nullptr, true, creature_admission);
            } else {
                luminumbra::ai::StimulusContext stimulus_context;
                stimulus_context.tick = current_tick;
                stimulus_context.world_clock = m_activeRegionsEnabled ? &m_worldClock : nullptr;
                stimulus_context.sample_position = m_metadata.spawnPoint;
                stimulus_context.weather = m_weatherSystem.get();
                stimulus_context.aether_level =
                    SampleStimulusAetherLevel(m_energyFieldState.get(),
                                              m_aetherFieldSystem.get(),
                                              m_metadata.spawnPoint,
                                              stimulus_context.aether_level);
                const luminumbra::ai::StimulusChannelRegistry stimulus_registry(stimulus_context);
                luminumbra::ai::RunInstinctSystemOnTick(
                    m_registry, current_tick, &stimulus_registry, true, creature_admission);
            }
        } else if (id == "agents.perception") {
            budget.Next(Stage::Perception, [&] {
                return SimParticipantCount<Comp::TransformComponent,
                                           Comp::PerceptionComponent,
                                           Comp::AwarenessComponent>(m_registry);
            });
            // Awareness feeds the next plan.
            luminumbra::ai::RunPerceptionSystemOnTick(
                m_registry, static_cast<float>(m_simulationClock.fixed_dt()), creature_admission);
        } else if (id == "agents.scent") {
            budget.Next(Stage::Scent, [&] {
                return (m_scentField &&
                        (HasScentParticipants(false) ||
                         SimParticipantCount<Comp::ForagerComponent>(m_registry) != 0))
                           ? static_cast<std::uint64_t>(kScentFieldCells) * kScentFieldCells *
                                 kScentFieldChannels
                           : 0ull;
            });
            scent_active = AdvanceNearScent(field_candidate);
        } else if (id == "agents.locomotion") {
            budget.Next(Stage::Locomotion, [&] {
                return SimParticipantCount<Comp::ActionPlanComponent,
                                           Comp::TransformComponent,
                                           Comp::LocomotionProfile>(m_registry);
            });
            luminumbra::ai::RunInstinctLocomotionOnTick(m_registry, creature_admission);
            if (scent_active && m_scentField) {
                luminumbra::ai::RunScentSteeringOnTick(m_registry,
                                                       *m_scentField,
                                                       ScentDomainOrigin(true),
                                                       ScentDomainOrigin(false),
                                                       kScentCellSize,
                                                       creature_admission);
            }
        } else {
            throw std::logic_error("Unknown agents task");
        }
    });
}

void GameSession::RunCreatureStages(std::uint64_t current_tick,
                                    luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                                    luminumbra::ai::CreatureTickAdmission* creature_admission,
                                    bool persistent_creatures,
                                    std::span<const entt::entity> controllers,
                                    SimulationTickTiming* timing) {
    using Stage = luminumbra::simulation::SimBudgetStage;
    namespace Comp = Luminumbra::Components;
    auto& schedule = *m_simulationSchedule;
    CreatureCounts counts;
    bool has_creatures = false;
    schedule.Run(schedule.creatures, [&](std::string_view id) {
        if (id == "creatures.brain") {
            budget.Next(Stage::Creatures, [&] {
                return SimParticipantCount<Comp::CreatureComponent, Comp::TransformComponent>(
                    m_registry);
            });
            auto creatures = m_registry.view<const Luminumbra::Components::CreatureComponent>();
            has_creatures = creatures.begin() != creatures.end();
            if (!has_creatures)
                return;
            std::function<void(entt::entity, const Vec3&)> move;
            if (persistent_creatures || !PlacedResidents().empty()) {
                move = [this, &counts](entt::entity entity, const Vec3& proposed) {
                    MoveCreature(entity, proposed, counts);
                };
            }
            luminumbra::ai::AdvanceCreatureWounds(m_registry, current_tick, m_speciesTable.get());
            luminumbra::ai::RunCreatureBrainSystemOnTick(
                m_registry,
                static_cast<float>(m_simulationClock.fixed_dt()),
                m_ecologyTuning,
                m_scentField.get(),
                ScentDomainOrigin(true),
                ScentDomainOrigin(false),
                kScentCellSize,
                true,
                m_speciesTable.get(),
                creature_admission,
                persistent_creatures,
                move,
                m_reproductionTuning.NaturalLifetimes());
        } else if (id == "creatures.seek_mates") {
            if (has_creatures) {
                luminumbra::ai::RunMateSeekingOnTick(m_registry,
                                                     m_reproductionTuning,
                                                     creature_admission,
                                                     persistent_creatures,
                                                     m_speciesTable.get());
            }
        } else if (id == "creatures.steering") {
            // Blend the preceding tick's pack, migration and territory biases.
            if (has_creatures) {
                luminumbra::ai::RunSteeringConsumerOnTick(m_registry, creature_admission);
            }
        } else if (id == "creatures.survival") {
            if (has_creatures) {
                luminumbra::ai::RunThirstOnTick(m_registry,
                                                static_cast<float>(m_simulationClock.fixed_dt()),
                                                m_thirstTuning,
                                                creature_admission,
                                                GeneratedWaterFinder());
                luminumbra::ai::RunScavengingOnTick(
                    m_registry, current_tick, m_scavengingTuning, creature_admission);
                luminumbra::ai::BlendCreatureSurvivalWishes(m_registry, creature_admission);
            }
        } else if (id == "creatures.physics") {
            if (has_creatures) {
                MeasureTickSlot(timing, &SimulationTickTiming::physics_ms, [&] {
                    StepCreatureFlight(creature_admission, persistent_creatures, counts);
                    if (m_physicsSystem) {
                        StepCreatureControllers(controllers, counts);
                    }
                    StepCreaturePhysicsAvatars(creature_admission);
                });
            }
        } else if (id == "bodies.step") {
            // The shared roster also steps in creature-free worlds.
            MeasureTickSlotIf(!m_bodyRoster.empty(),
                              timing,
                              &SimulationTickTiming::body_step_ms,
                              [&] { StepBodyRoster(current_tick, creature_admission); });
        } else if (id == "creatures.mating") {
            // Resolve mating after movement with the same world seed and tick.
            if (!has_creatures)
                return;
            // A newborn never starts inside a resident, where nothing could move it free.
            const auto people = PlacedResidents();
            const std::function<bool(const Vec3&)> birth_blocked =
                people.empty() ? std::function<bool(const Vec3&)>{} : [people](const Vec3& at) {
                    return Residents::Blocks(people, at, at);
                };
            const auto repro =
                luminumbra::ai::RunMatingResolveOnTick(m_registry,
                                                       current_tick,
                                                       static_cast<std::uint64_t>(m_numericSeed),
                                                       m_reproductionTuning,
                                                       m_speciesTable.get(),
                                                       creature_admission,
                                                       CreatureRegionLedger(persistent_creatures),
                                                       CreatureDistantPolicy(persistent_creatures),
                                                       birth_blocked,
                                                       CreatureBirthGround());
            if (repro.born > 0) {
                LUMINUMBRA_CORE_INFO(
                    ": {} offspring born (sexual) at tick {}", repro.born, current_tick);
            }
        } else {
            throw std::logic_error("Unknown creatures task");
        }
    });
}

GameSession::RegionalEnergyStep*
GameSession::RunFieldStages(std::uint64_t current_tick,
                            luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                            FieldPageState* field_candidate) {
    RegionalEnergyStep* scheduled_energy = nullptr;
    using Stage = luminumbra::simulation::SimBudgetStage;
    auto& schedule = *m_simulationSchedule;
    if (m_activeRegionsEnabled && m_windFieldSystem && m_weatherSystem) {
        schedule.Run(schedule.regional_climate, [&](std::string_view) {
            // A distinct stage owns the whole clock-driven wind/weather sequence.
            // Count each input field cell once (wind + weather = 8192), not
            // rebuild passes: UpdateFromClock rebuilds wind twice around weather.
            // Wind and Weather have no samples on this path; see telemetry v2.
            budget.Next(Stage::WindWeather, [] {
                return static_cast<std::uint64_t>(Systems::kWindExtentCells) *
                           Systems::kWindExtentCells +
                       static_cast<std::uint64_t>(Systems::kWeatherExtentCells) *
                           Systems::kWeatherExtentCells;
            });
            StepRegionalWeather(field_candidate, current_tick);
            m_weatherSystem->UpdateFromClock(
                current_tick, m_ambientFieldAnchor, *m_windFieldSystem);
        });
    } else {
        schedule.Run(schedule.climate, [&](std::string_view id) {
            if (id == "fields.wind") {
                budget.Next(Stage::Wind, [&] {
                    return m_windFieldSystem
                               ? static_cast<std::uint64_t>(Systems::kWindExtentCells) *
                                     Systems::kWindExtentCells
                               : 0ull;
                });
                if (m_windFieldSystem) {
                    m_windFieldSystem->ClearStormPerturbations();
                    if (m_weatherSystem) {
                        for (const Systems::StormCell& storm : m_weatherSystem->StormCells()) {
                            m_windFieldSystem->InjectStormPerturbation({
                                storm.center_world,
                                96.0f,
                                storm.velocity,
                                storm.intensity,
                            });
                        }
                    }
                    m_windFieldSystem->Update(current_tick, m_metadata.spawnPoint);
                }
            } else if (id == "fields.weather") {
                budget.Next(Stage::Weather, [&] {
                    return m_weatherSystem
                               ? static_cast<std::uint64_t>(Systems::kWeatherExtentCells) *
                                     Systems::kWeatherExtentCells
                               : 0ull;
                });
                if (m_weatherSystem) {
                    m_weatherSystem->Update(
                        current_tick, m_metadata.spawnPoint, m_windFieldSystem.get());
                }
            } else {
                throw std::logic_error("Unknown climate task");
            }
        });
    }
    schedule.Run(schedule.fields, [&](std::string_view id) {
        if (id == "fields.aether") {
            budget.Next(Stage::Aether, [&] {
                return m_aetherFieldSystem
                           ? static_cast<std::uint64_t>(Systems::kAetherExtentCells) *
                                 Systems::kAetherExtentCells
                           : 0ull;
            });
            if (m_aetherFieldSystem) {
                m_aetherFieldSystem->Update(current_tick,
                                            m_activeRegionsEnabled ? m_ambientFieldAnchor
                                                                   : m_metadata.spawnPoint,
                                            m_windFieldSystem.get());
            }
        } else if (id == "fields.energy") {
            budget.Next(Stage::Energy, [&] {
                return m_energyFieldState ? m_energyFieldState->page_count() : 0ull;
            });
            scheduled_energy = AdvanceEnergy(current_tick);
        } else {
            throw std::logic_error("Unknown fields task");
        }
    });
    return scheduled_energy;
}

void GameSession::RunGrowthStages(std::uint64_t current_tick,
                                  luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                                  entt::registry& foliage_registry,
                                  const RegionConsumerGate& foliage_gate,
                                  bool elapsed_consumers) {
    using Stage = luminumbra::simulation::SimBudgetStage;
    auto& schedule = *m_simulationSchedule;
    namespace Comp = Luminumbra::Components;
    namespace fol = luminumbra::foliage;
    constexpr int kFoliageFieldCells = 256;   // grid extent (cells)
    constexpr float kFoliageFieldCell = 1.0f; // metres / cell
    const float foliageOriginX =
        m_metadata.spawnPoint.x - kFoliageFieldCells * kFoliageFieldCell * 0.5f;
    const float foliageOriginZ =
        m_metadata.spawnPoint.z - kFoliageFieldCells * kFoliageFieldCell * 0.5f;
    // Irrigation and soil must be fresh when the growth sampler reads them.
    schedule.Run(schedule.growth, [&](std::string_view id) {
        if (id == "plants.irrigation") {
            budget.Next(Stage::Irrigation, [&] {
                return (!m_activeRegionsEnabled || !m_regionSchedule.due.empty()) &&
                               SimParticipantCount<Comp::WaterSourceComponent>(foliage_registry) !=
                                   0
                           ? static_cast<std::uint64_t>(kFoliageFieldCells) * kFoliageFieldCells
                           : 0ull;
            });
            if (!m_activeRegionsEnabled &&
                !foliage_registry.view<Comp::WaterSourceComponent>().empty()) {
                if (!m_irrigationGrid)
                    m_irrigationGrid = std::make_unique<fol::IrrigationGrid>(kFoliageFieldCells,
                                                                             kFoliageFieldCells);
                fol::RunIrrigationOnTick(foliage_registry,
                                         *m_irrigationGrid,
                                         foliageOriginX,
                                         foliageOriginZ,
                                         kFoliageFieldCell,
                                         foliage_gate);
            }
        } else if (id == "plants.soil") {
            budget.Next(Stage::Soil, [&] {
                return (!m_activeRegionsEnabled || !m_regionSchedule.due.empty()) &&
                               (m_soilGrid || SimParticipantCount<Comp::SoilFeederComponent>(
                                                  foliage_registry) != 0)
                           ? static_cast<std::uint64_t>(kFoliageFieldCells) * kFoliageFieldCells
                           : 0ull;
            });
            if (!m_activeRegionsEnabled &&
                (m_soilGrid || !foliage_registry.view<Comp::SoilFeederComponent>().empty())) {
                if (!m_soilGrid)
                    m_soilGrid =
                        std::make_unique<fol::SoilGrid>(kFoliageFieldCells, kFoliageFieldCells);
                fol::RunSoilNutrientOnTick(foliage_registry,
                                           *m_soilGrid,
                                           foliageOriginX,
                                           foliageOriginZ,
                                           kFoliageFieldCell,
                                           foliage_gate);
            }
        } else if (id == "plants.growth") {
            budget.Next(Stage::Plants, [&] {
                return SimParticipantCount<Comp::PlantTag,
                                           Comp::PlantGrowthComponent,
                                           Comp::PlantGenomeComponent,
                                           Comp::TransformComponent>(foliage_registry);
            });
            // Temperature, light, soil, weather, and irrigation are sampled below.
            if (!foliage_registry.view<const Luminumbra::Components::PlantTag>().empty()) {
                if (!m_plantTerrainCache) {
                    m_plantTerrainCache =
                        std::make_unique<luminumbra::foliage::PlantTerrainCache>();
                }
                m_plantTerrainCache->BeginTick(m_worldSystem.get());
                const auto plant_env = [this, current_tick](
                                           const Luminumbra::Components::TransformComponent& tf) {
                    luminumbra::foliage::PlantEnvSample s;
                    const Luminumbra::Vec3 p = tf.position;
                    // Moisture: weather precipitation (rain -> growth) + irrigation (player
                    // watering).
                    const float precip =
                        m_weatherSystem ? m_weatherSystem->PrecipitationAt(p) : 0.0f;
                    s.moisture = luminumbra::foliage::clamp01(0.30f + precip * 0.70f);
                    // fold the freshly-updated IRRIGATION grid (milli 0..1000) into moisture —
                    // watered cells grow better (watered-beats-dry). No grid -> unchanged.
                    if (m_activeRegionsEnabled || m_irrigationGrid) {
                        const int moist = FoliageStep::Sample(*this, p, false);
                        s.moisture = luminumbra::foliage::clamp01(
                            s.moisture + static_cast<float>(moist) / 1000.0f * 0.5f);
                    }
                    const auto terrain = m_plantTerrainCache->At(m_worldSystem.get(), p.x, p.z);
                    s.soil_quality = terrain.soil;
                    // fold the freshly-updated SOIL-NUTRIENT grid (milli 0..1000) into soil
                    // quality. Foragers/feeders DEPLETE the cell, so a monoculture on one cell
                    // starves itself (monoculture-starves). No grid -> unchanged terrain
                    // quality.
                    if ((m_activeRegionsEnabled && m_foliageStep->pages.soil().initialized(
                                                       luminumbra::foliage::FoliageCell(p))) ||
                        m_soilGrid) {
                        const int nut = FoliageStep::Sample(*this, p, true);
                        // NutrientAt is milli-of-milli (kSoilBaseline == 1.0 nutrient), so
                        // normalise by kSoilBaseline (NOT 1000) to a [0,1] fraction before
                        // blending.
                        const float nutFrac =
                            static_cast<float>(nut) /
                            static_cast<float>(luminumbra::foliage::kSoilBaseline);
                        s.soil_quality =
                            luminumbra::foliage::clamp01(s.soil_quality * 0.5f + nutFrac * 0.5f);
                    }
                    s.temperature = terrain.temperature;
                    // Real day/night light from the sim clock. Triangular day
                    // curve peaking at noon, with a twilight floor so growth slows (not halts)
                    // at night. kTicksPerDay = 20-min day @30Hz (mirrors the circadian slot).
                    constexpr std::uint64_t kTicksPerDay = 30ull * 60ull * 20ull;
                    const float tod01 =
                        m_activeRegionsEnabled
                            ? static_cast<float>(m_worldClock.solar_phase(current_tick))
                            : static_cast<float>(current_tick % kTicksPerDay) /
                                  static_cast<float>(kTicksPerDay);
                    const float noonDist = tod01 < 0.5f ? (0.5f - tod01) : (tod01 - 0.5f);
                    const float day = 1.0f - 2.0f * noonDist; // 0 at midnight -> 1 at noon
                    s.light = luminumbra::foliage::clamp01(0.15f + 0.85f * day);
                    //  (season): a deterministic ANNUAL temperature swing folded onto the
                    //  terrain
                    // temp so growth varies across the year — colder in winter (slower growth +
                    // cold stress), warmer in summer. Triangular (libm-free) over a year of
                    // kSeasonDays in-game days; tick-based -> run==replay (kSeasonSeedOffset 37
                    // reserved, no RNG). Only opt-in plant rosters run this, so the canonical
                    // (no-plant) world is unchanged.
                    constexpr std::uint64_t kSeasonDays = 8ull;
                    const std::uint64_t kTicksPerYear = kTicksPerDay * kSeasonDays;
                    const float season01 =
                        m_activeRegionsEnabled
                            ? static_cast<float>(m_worldClock.year_phase(current_tick))
                            : static_cast<float>(current_tick % kTicksPerYear) /
                                  static_cast<float>(kTicksPerYear);
                    const float midDist = season01 < 0.5f ? (0.5f - season01) : (season01 - 0.5f);
                    const float warmth = 1.0f - 2.0f * midDist; // 0 = midwinter -> 1 = midsummer
                    constexpr float kSeasonAmplitude = 0.30f;   // +-0.15 temperature swing
                    s.temperature = luminumbra::foliage::clamp01(
                        s.temperature + (warmth - 0.5f) * kSeasonAmplitude);
                    return s;
                };
                if (elapsed_consumers) {
                    luminumbra::foliage::RunRegionalPlantGrowthOnTick(
                        foliage_registry,
                        current_tick,
                        plant_env,
                        foliage_gate,
                        m_foliageStep->growth_entities);
                } else {
                    luminumbra::foliage::RunPlantGrowthSystemOnTick(
                        foliage_registry, current_tick, plant_env, foliage_gate);
                }
                m_plantTerrainCache->EndTick();
            }
        } else {
            throw std::logic_error("Unknown growth task");
        }
    });
}

void GameSession::RunEcologyStages(std::uint64_t current_tick,
                                   luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
                                   entt::registry& foliage_registry,
                                   const RegionConsumerGate& foliage_gate,
                                   bool elapsed_consumers,
                                   FoliageStep* foliage_step,
                                   const Vec2& windXZ) {
    using Stage = luminumbra::simulation::SimBudgetStage;
    auto& schedule = *m_simulationSchedule;
    namespace Comp = Luminumbra::Components;
    namespace fol = luminumbra::foliage;
    schedule.Run(schedule.ecology, [&](std::string_view id) {
        if (id == "ecology.pollination") {
            schedule.ecology_trace.record("phase", "Ecology", id);
            budget.Next(Stage::Pollination, [&] {
                return SimParticipantCount<Comp::PollinationTag,
                                           Comp::PlantGenomeComponent,
                                           Comp::PlantGrowthComponent,
                                           Comp::TransformComponent,
                                           Comp::PollinationComponent>(foliage_registry);
            });
            if (!foliage_registry.view<Comp::PlantGenomeComponent>().empty()) {
                if (elapsed_consumers) {
                    fol::RunPollinationRegional(foliage_registry,
                                                current_tick,
                                                foliage_gate,
                                                windXZ,
                                                0,
                                                m_plantMutationRate);
                } else {
                    fol::RunPollinationOnTick(foliage_registry,
                                              current_tick,
                                              windXZ,
                                              0,
                                              m_plantMutationRate,
                                              foliage_gate);
                }
            }
        } else if (id == "ecology.disease") {
            schedule.ecology_trace.record("phase", "Ecology", id);
            budget.Next(Stage::Disease, [&] {
                return SimParticipantCount<Comp::PlantTag,
                                           Comp::PlantHealthComponent,
                                           Comp::TransformComponent>(foliage_registry);
            });
            if (!foliage_registry.view<Comp::PlantHealthComponent>().empty()) {
                if (elapsed_consumers) {
                    fol::RunPlantDiseaseRegional(foliage_registry, current_tick, foliage_gate);
                } else {
                    fol::RunPlantDiseaseOnTick(foliage_registry, current_tick, 0, foliage_gate);
                }
            }
        } else if (id == "ecology.crops") {
            // Reseeding consumes the just-pollinated genome.
            budget.Next(Stage::Crops, [&] {
                return SimParticipantCount<Comp::CropLifecycleComponent,
                                           Comp::PlantGrowthComponent,
                                           Comp::PlantGenomeComponent,
                                           Comp::TransformComponent>(foliage_registry);
            });
            if (!foliage_registry.view<Comp::CropLifecycleComponent>().empty()) {
                FoliageStep::RunCropLifecycle(*this,
                                              foliage_step,
                                              foliage_registry,
                                              current_tick,
                                              foliage_gate,
                                              elapsed_consumers);
            }
        } else {
            throw std::logic_error("Unknown ecology task");
        }
    });
}

void GameSession::RunWildlifeStages(
    std::uint64_t current_tick,
    luminumbra::simulation::SimBudgetTelemetry::TickScope& budget,
    entt::registry& foliage_registry,
    const RegionConsumerGate& foliage_gate,
    bool elapsed_consumers,
    FoliageStep* foliage_step,
    const Vec2& windXZ,
    const luminumbra::ai::CreatureTickAdmission* creature_admission) {
    using Stage = luminumbra::simulation::SimBudgetStage;
    auto& schedule = *m_simulationSchedule;
    namespace Comp = Luminumbra::Components;
    auto& living_registry = foliage_registry;
    schedule.Run(schedule.wildlife, [&](std::string_view id) {
        if (id == "ecology.fire") {
            budget.Next(Stage::Fire, [&] {
                return SimParticipantCount<Comp::CombustibleComponent, Comp::TransformComponent>(
                    foliage_registry);
            });
            if (!foliage_registry.view<Comp::CombustibleComponent>().empty()) {
                SimulationSchedule::SpreadFire(*this,
                                               foliage_registry,
                                               current_tick,
                                               windXZ,
                                               foliage_gate,
                                               creature_admission,
                                               elapsed_consumers);
            }
        } else if (id == "ecology.grazing") {
            budget.Next(Stage::Grazing, [&] {
                return SimParticipantCount<Comp::GrazeableComponent, Comp::TransformComponent>(
                    foliage_registry);
            });
            if (!foliage_registry.view<Comp::GrazeableComponent>().empty()) {
                if (elapsed_consumers) {
                    luminumbra::ai::RunWildlifeFoliageOnTick<true>(foliage_registry,
                                                                   current_tick,
                                                                   m_wildlifeFoliageTuning,
                                                                   foliage_gate,
                                                                   creature_admission);
                } else {
                    luminumbra::ai::RunWildlifeFoliageOnTick(foliage_registry,
                                                             current_tick,
                                                             m_wildlifeFoliageTuning,
                                                             foliage_gate,
                                                             creature_admission);
                }
            }
        } else if (id == "ecology.lifespan") {
            budget.Next(Stage::Lifespan, [&] {
                return SimParticipantCount<Comp::MortalComponent>(foliage_registry);
            });
            if (!foliage_registry.view<Comp::MortalComponent>().empty()) {
                if (elapsed_consumers) {
                    luminumbra::ai::RunLifespanOnTick<true>(
                        foliage_registry, current_tick, foliage_gate, creature_admission);
                } else {
                    luminumbra::ai::RunLifespanOnTick(
                        foliage_registry, current_tick, foliage_gate, creature_admission);
                }
            }
        } else if (id == "ecology.alarm") {
            budget.Next(Stage::Alarm, [&] {
                return SimParticipantCount<Comp::AlarmComponent,
                                           Comp::CreatureComponent,
                                           Comp::TransformComponent>(foliage_registry);
            });
            if (!living_registry.view<Comp::AlarmComponent>().empty())
                luminumbra::ai::RunHerdAlarmOnTick(living_registry,
                                                   static_cast<float>(m_simulationClock.fixed_dt()),
                                                   creature_admission,
                                                   elapsed_consumers);
        } else if (id == "ecology.decay") {
            // A detached stage is cleared and re-copied each tick. Borrow the live
            // roster (same handles) so the copy's signals never churn index nodes.
            const auto& decay_participants = luminumbra::ai::DecompositionParticipants(
                foliage_step ? m_registry : living_registry);
            budget.Next(Stage::Decay, [&] { return decay_participants.size(); });
            // A detached stage is bounded by its staged decay pool as well as the live roster.
            luminumbra::ai::RunDecompositionStage(living_registry,
                                                  current_tick,
                                                  creature_admission,
                                                  foliage_gate,
                                                  decay_participants,
                                                  foliage_step,
                                                  elapsed_consumers);
        } else {
            throw std::logic_error("Unknown wildlife task");
        }
    });
    auto& assignment_registry = elapsed_consumers ? living_registry : m_registry;
    const auto* elapsed_gate = elapsed_consumers ? &foliage_gate : nullptr;
    schedule.current.registry = &assignment_registry;
    schedule.Run(schedule.behaviour, [&](std::string_view id) {
        if (id == "agents.circadian") {
            // Circadian: diurnal/nocturnal activity from a tick-derived day fraction.
            budget.Next(Stage::Circadian, [&] {
                return SimParticipantCount<Comp::CircadianComponent>(assignment_registry);
            });
            if (!assignment_registry.view<Comp::CircadianComponent>().empty()) {
                constexpr std::uint64_t kTicksPerDay = 30ull * 60ull * 20ull; // 20-min day @30Hz
                const float tod01 = m_activeRegionsEnabled
                                        ? static_cast<float>(m_worldClock.solar_phase(current_tick))
                                        : static_cast<float>(current_tick % kTicksPerDay) /
                                              static_cast<float>(kTicksPerDay);
                luminumbra::ai::RunCircadianOnTick(assignment_registry,
                                                   tod01,
                                                   m_circadianAmplitude,
                                                   creature_admission,
                                                   elapsed_gate);
            }
        } else if (id == "agents.territory") {
            budget.Next(Stage::Territory, [&] {
                return SimParticipantCount<Comp::TerritoryComponent, Comp::TransformComponent>(
                    assignment_registry);
            });
            if (!assignment_registry.view<Comp::TerritoryComponent>().empty())
                luminumbra::ai::RunTerritoryOnTick(
                    assignment_registry, current_tick, creature_admission, elapsed_gate);
        } else if (id == "agents.packs") {
            budget.Next(Stage::Packs, [&] {
                return SimParticipantCount<Comp::PackHunterComponent,
                                           Comp::CreatureComponent,
                                           Comp::TransformComponent>(living_registry);
            });
            if (!living_registry.view<Comp::PackHunterComponent>().empty())
                luminumbra::ai::RunPredatorPackOnTick(
                    living_registry, current_tick, creature_admission, elapsed_gate);
        } else if (id == "agents.migration") {
            budget.Next(Stage::Migration, [&] {
                return SimParticipantCount<Comp::MigratoryComponent, Comp::TransformComponent>(
                    assignment_registry);
            });
            if (!assignment_registry.view<Comp::MigratoryComponent>().empty()) {
                constexpr std::uint64_t kTicksPerYear = 30ull * 60ull * 60ull; // ~1h year @30Hz
                const float season01 =
                    m_activeRegionsEnabled
                        ? static_cast<float>(m_worldClock.spring_phase(current_tick))
                        : static_cast<float>(current_tick % kTicksPerYear) /
                              static_cast<float>(kTicksPerYear);
                luminumbra::ai::RunMigrationOnTick(
                    assignment_registry, season01, creature_admission, elapsed_gate);
            }
        } else {
            throw std::logic_error("Unknown behaviour task");
        }
    });
}

std::uint32_t GameSession::TickSimulation(double frame_dt,
                                          bool defer_water_authority,
                                          SimulationTickTiming* timing) {
    LUMIN_PROFILE_ZONE_N("Simulation");
    if (m_regionFault) {
        // No later tick will execute the queue.
        if (m_simulationCommands.PendingCount() != 0) {
            try {
                RestartCommandTicks();
            } catch (const std::bad_alloc&) {
                // Reporting cancelled commands can also run out of memory.
            }
        }
        return 0;
    }
    // Queued work belongs to this next tick; only reentrant batches must refuse.
    if (m_activeRegionsEnabled && m_simulationBatchInProgress)
        return 0;
    class BatchGuard {
    public:
        BatchGuard(bool& value, bool enabled)
            : m_active(value)
            , m_previous(value) {
            m_active = enabled;
        }
        ~BatchGuard() {
            m_active = m_previous;
        }

    private:
        bool& m_active;
        bool m_previous;
    };
    const BatchGuard guard(m_simulationBatchInProgress, m_activeRegionsEnabled);
    try {
        if (frame_dt > 0 && !FoliageStep::ReadyForTick(*this)) {
            return 0;
        }
    } catch (const std::exception& error) {
        LatchRegionFault(m_worldClock.tick(), error.what());
        return 0;
    }
    const auto prior_clock = m_simulationClock;
    std::uint32_t ticks_executed;
    if (m_activeRegionsEnabled) {
        auto advanced_clock = m_simulationClock;
        ticks_executed = advanced_clock.advance(frame_dt);
        if (!m_worldClock.can_advance(ticks_executed))
            throw std::overflow_error("World clock tick limit reached");
        m_simulationClock = advanced_clock;
    } else {
        ticks_executed = m_simulationClock.advance(frame_dt);
    }
    if (ticks_executed == 0) {
        return 0;
    }

    // Tick ids are 1-based; the clock already advanced past this frame's
    // ticks, so recover the id of the first one.
    const std::uint64_t first_tick = m_simulationClock.tick_count() - ticks_executed + 1;
    const SimulationSchedule::TickScope tick_scope(*m_simulationSchedule, *this);
    for (std::uint32_t i = 0; i < ticks_executed; ++i) {
        const std::uint64_t current_tick = first_tick + i;
        auto& schedule = *m_simulationSchedule;
        // The legacy clock already counts the whole batch. Preflight can only keep
        // the ticks completed before this one.
        schedule.current.tick = current_tick - 1;
        // Standalone session hosts also step creature controllers. Reuse a host's
        // successful barrier for this tick; otherwise prepare before any tick writes.
        if (!PrepareSimulationCollisions(current_tick)) {
            if (m_regionFault)
                return i;
            m_simulationClock.return_unconsumed_ticks(ticks_executed - i);
            SettleWaterAuthority(defer_water_authority);
            return i; // Retry this unconsumed tick with the same simulation inputs.
        }
        m_plantScanShared = false;
        schedule.current.tick = current_tick;
        schedule.current.registry = &m_registry;
        if (SimulationHostIntegrationEnabled()) {
            try {
                schedule.Run(schedule.physics, [&](std::string_view) {
                    MeasureTickSlot(
                        timing, &SimulationTickTiming::physics_ms, [&] { StepHostPhysics(); });
                });
            } catch (const SimulationSchedule::PlantPublicationFailure&) {
                return i + 1;
            }
        }
        if (i != 0 && m_foliageStep) {
            // Each fixed simulation update has its own replay allowance, even
            // when several updates share one host frame.
            m_foliageStep->advanced = false;
            m_foliageStep->advanced_steps = 0;
        }
        using Stage = luminumbra::simulation::SimBudgetStage;
        luminumbra::simulation::SimBudgetTelemetry::TickScope budget(m_simBudgetTelemetry,
                                                                     current_tick);
        using RegionStage = luminumbra::simulation::SimRegionStage;

        // An unrelated fault may leave live edits. A failed publication itself has
        // already stopped the world and must never be retried by a later consumer.
        const auto finish_fault = [&] {
            if (m_worldUsable && !PublishGrownTrunks()) {
                try {
                    LUMINUMBRA_CORE_ERROR(
                        "Plant collision publication failed during fault recovery");
                } catch (...) {
                    // Keep the original fault even if logging the secondary failure throws.
                }
            }
            return i + 1;
        };
        try {
            if (m_activeRegionsEnabled)
                m_regionCompletedWork.clear();
            // Host physics has stepped in both host modes. Everything else sees the commands.
            if (m_simulationCommands.PendingCount() != 0)
                m_grownTrunks.RequireScan();
            ApplyQueuedCommands(current_tick);
            if (m_grownTrunks.has_edits() && !PublishGrownTrunks())
                return i + 1;
            // Only now: a command that edits the world stamps its region with the last completed
            // tick, as an edit between two ticks does. The scheduler refuses a stamp of this tick.
            if (m_activeRegionsEnabled)
                m_worldClock.set_tick(current_tick);
            FoliageStep::Initialize(*this);
            if (m_activeRegionsEnabled) {
                // From scheduling through publication, saved stamps must
                // never claim foliage work that has not reached the live fields.
                m_foliageStep->incomplete = true;
            }
            const FoliageStep::Guard foliage_guard{*this};
            schedule.Run(schedule.activation, [&](std::string_view id) {
                if (id == "regions.sync") {
                    SyncCreatureRegionsWhen(m_activeRegionsEnabled);
                } else if (id == "regions.schedule") {
                    if (!m_activeRegionsEnabled) {
                        // Still reports zero region work, so every counter has one row per tick.
                        RunRegionScheduler(current_tick);
                        return;
                    }
                    m_simBudgetTelemetry.MeasureRegion(
                        RegionStage::RegionSchedule,
                        current_tick,
                        [&] { RunRegionScheduler(current_tick); },
                        [&] { return static_cast<std::uint64_t>(m_regionSchedule.due.size()); });
                } else {
                    throw std::logic_error("Unknown activation task");
                }
            });
            if (m_regionFault)
                return finish_fault();
            if (m_activeRegionsEnabled) {
                PopulateActiveRegions();
                schedule.Run(schedule.ground,
                             [&](std::string_view) { AdvanceGroundObjects(current_tick); });
                if (m_regionFault)
                    return finish_fault();
            }

            bool persistent_creatures = false;
            luminumbra::ai::CreatureTickAdmission* creature_admission = nullptr;
            std::vector<entt::entity> controllers;
            const bool elapsed_consumers =
                m_activeRegionsEnabled && m_authorityProfile.elapsed_consumers;
            schedule.Run(schedule.admission, [&](std::string_view id) {
                if (id == "creatures.regions") {
                    persistent_creatures = AdvancePersistentCreatureRegions();
                    if (elapsed_consumers) {
                        m_foliageStep->CaptureWindows(*this);
                    }
                } else if (id == "creatures.admit") {
                    const auto creature_gate = FoliageStep::Gate(*this, m_registry, nullptr);
                    creature_admission =
                        CaptureCreatureTickAdmission(m_registry,
                                                     m_activeRegionsEnabled,
                                                     creature_gate,
                                                     CreatureRegionLedger(persistent_creatures));
                    controllers =
                        PrepareCreatureControllersWhen(persistent_creatures, creature_admission);
                } else if (id == "creatures.coarse") {
                    AdvanceCoarseCreaturesWhen(persistent_creatures, creature_admission);
                } else {
                    throw std::logic_error("Unknown admission task");
                }
            });

            auto scheduled_fields = schedule.Boundary(schedule.field_preparation, [&] {
                if (!m_activeRegionsEnabled)
                    return PrepareScheduledFieldPages(current_tick);
                std::optional<FieldPageState> prepared;
                m_simBudgetTelemetry.MeasureRegion(
                    RegionStage::FieldPages,
                    current_tick,
                    [&] { prepared = PrepareScheduledFieldPages(current_tick); },
                    [&] {
                        return CompletedUnits(m_regionCompletedWork, &RegionWork::page_updates);
                    });
                return prepared;
            });
            auto* field_candidate = scheduled_fields ? &*scheduled_fields : nullptr;
            m_regionalFieldView = field_candidate;
            RunAgentStages(current_tick, budget, creature_admission, field_candidate);
            RunCreatureStages(current_tick,
                              budget,
                              creature_admission,
                              persistent_creatures,
                              controllers,
                              timing);
            // Foliage commit, ecology and event callbacks can all write raw payloads.
            m_grownTrunks.RequireScan();
            auto* scheduled_energy = RunFieldStages(current_tick, budget, field_candidate);
            const RegionalEnergyStep::Guard energy_guard{scheduled_energy};

            auto* foliage_step =
                schedule.Boundary(schedule.foliage, [&] { return FoliageStep::Prepare(*this); });
            auto& foliage_registry = foliage_step             ? foliage_step->registry.registry()
                                     : m_activeRegionsEnabled ? m_foliageStep->idle_registry
                                                              : m_registry;
            const auto foliage_gate = FoliageStep::Gate(*this, foliage_registry, foliage_step);
            schedule.current.registry = &foliage_registry;

            RunGrowthStages(
                current_tick, budget, foliage_registry, foliage_gate, elapsed_consumers);
            // Wind coupling: fire spreads + pollen drifts DOWNWIND, sampled from the
            // (already deterministic, already-hashed) wind field at the anchor.
            const ::Luminumbra::Vec2 windXZ =
                m_windFieldSystem ? m_windFieldSystem->SampleWind(m_metadata.spawnPoint)
                                  : ::Luminumbra::Vec2(0.0f);

            RunEcologyStages(current_tick,
                             budget,
                             foliage_registry,
                             foliage_gate,
                             elapsed_consumers,
                             foliage_step,
                             windXZ);
            if (m_regionFault)
                return finish_fault();
            RunWildlifeStages(current_tick,
                              budget,
                              foliage_registry,
                              foliage_gate,
                              elapsed_consumers,
                              foliage_step,
                              windXZ,
                              creature_admission);
            schedule.current.registry = &m_registry;

            const auto deliver_events = [&] {
                schedule.Boundary(foliage_step ? schedule.late_events : schedule.early_events, [&] {
                    budget.Next(Stage::Events,
                                [&] { return m_simulationEventBus.pending_count(); });
                    if (m_activeRegionsEnabled) {
                        m_simulationEventBus.drain_without_capture(
                            current_tick, [this] { return !m_regionFault; });
                    } else {
                        m_simulationEventBus.drain_without_capture(current_tick);
                    }
                    budget.Finish();
                });
            };
            if (!foliage_step) {
                deliver_events();
            }
            if (m_regionFault)
                return finish_fault();
            schedule.Run(schedule.publication, [&](std::string_view id) {
                if (id == "regions.consumers") {
                    if (m_activeRegionsEnabled) {
                        PublishRegionConsumers(
                            field_candidate, scheduled_energy, defer_water_authority);
                    } else {
                        SettleWaterAuthority(defer_water_authority);
                    }
                } else if (id == "foliage.publish") {
                    if (foliage_step) {
                        foliage_step->Commit(*this);
                    } else if (m_activeRegionsEnabled) {
                        m_foliageStep->CompleteIdleTicks(*this);
                    }
                    if (m_activeRegionsEnabled && m_rebuildFoliageEachTick &&
                        m_foliageStep->committed) {
                        // Full scans may allocate. Keep them outside the no-throw commit.
                        m_foliageStep->RebuildReferenceSchedule(m_activeRegionLedger);
                        m_foliageStep->RebuildPublishedDeadlines(*this);
                        m_foliageStep->UpdateFarmingGate(*this);
                    }
                } else {
                    throw std::logic_error("Unknown publication task");
                }
            });
            if (foliage_step) {
                // Callbacks use the live registry. Publish first so they observe
                // same-tick births/deaths and their writes cannot be overwritten.
                // Foliage IDs reach the shared allocator before callback allocations.
                deliver_events();
                if (!RegionalWaterEnabled()) {
                    SettleWaterAuthority(defer_water_authority);
                }
            }
            // Commit and callbacks may have written the live roster even on a fault.
            if (!PublishGrownTrunks() || m_regionFault) {
                return i + 1;
            }
            schedule.Run(schedule.completion, [&](std::string_view id) {
                if (id == "water.regional") {
                    MeasureTickSlotIf(RegionalWaterEnabled(),
                                      timing,
                                      &SimulationTickTiming::water_ms,
                                      [&] { UpdateRegionalWaterFromSimulation(); });
                } else if (id == "creatures.cleanup") {
                    // All tick consumers/callbacks have finished and staged decay is live.
                    // Later hash/render consumers build fresh views of the published roster.
                    luminumbra::ai::CleanupNewbornCarcasses(m_registry);
                } else if (id == "regions.complete") {
                    // Foliage callbacks and regional water can still refuse after their registry
                    // publication. Keep ambient authority staged until every consumer succeeds.
                    PublishRegionCompletedWork(scheduled_energy, defer_water_authority);
                } else if (id == "fields.publish") {
                    if (field_candidate) {
                        m_activeRegionLedger.commit_owner_adoption();
                        m_fieldPages.adopt_weather_state(*field_candidate);
                        m_fieldPages.adopt_scheduled_pages(std::move(*field_candidate),
                                                           m_scheduledFieldBuffers);
                    }
                    m_regionalFieldView = nullptr;
                } else if (id == "creatures.sync") {
                    SyncCreatureRegionsWhen(persistent_creatures);
                } else if (id == "traces.advance") {
                    AdvanceSimulatedTraces(current_tick);
                } else if (id == "terrain.destruction") {
                    // Terrain edits must see the published regional ledger and live roster.
                    m_destruction.clear_events();
                    m_destruction.tick(m_registry, static_cast<std::uint32_t>(current_tick));
                } else {
                    throw std::logic_error("Unknown completion task");
                }
            });
            if (m_regionFault)
                return finish_fault();
        } catch (const SimulationSchedule::PlantPublicationFailure&) {
            return i + 1;
        } catch (const SessionFault& error) {
            LatchRegionFault(current_tick, error.what());
            return finish_fault();
        } catch (const std::exception& error) {
            if (!m_activeRegionsEnabled) {
                if (!PublishGrownTrunks())
                    return i + 1;
                throw;
            }
            LatchRegionFault(current_tick, error.what());
            return finish_fault();
        } catch (...) {
            if (!m_activeRegionsEnabled) {
                if (!PublishGrownTrunks())
                    return i + 1;
                throw;
            }
            LatchRegionFault(current_tick, "Unknown simulation consumer fault");
            return finish_fault();
        }
        if (!PublishGrownTrunks())
            return i + 1;
        if (FoliageStep::PauseBatch(*this, prior_clock, i + 1)) {
            return i + 1;
        }
    }
    return ticks_executed;
}

namespace {
// Keep universal admission separate from the selected preset's dependencies.
WorldConfigValidationResult
ValidateWorldConfigInputs(const std::string& root_path,
                          const std::string& worldType,
                          const std::vector<std::filesystem::path>& required_assets) {
    WorldConfigValidationResult result;
    result.ok = true;

    if (!IsSafeWorldType(worldType)) {
        AddValidationError(result,
                           "world type must be non-empty and must not contain path separators: " +
                               worldType);
        return result;
    }

    const fs::path root = RuntimeRoot(root_path);
    result.preset_path = PresetPathFor(root_path, worldType);
    if (!fs::exists(result.preset_path)) {
        AddValidationError(result,
                           "missing world preset: " +
                               Filesystem::GenericUtf8PathString(result.preset_path));
    }

    // Runtime assets apply to every preset (the client registers shaders/RML/fonts;
    // a headless host registers none).
    for (const fs::path& relative : required_assets) {
        const fs::path path = root / relative;
        if (!fs::exists(path)) {
            AddValidationError(result,
                               "missing required runtime asset: " +
                                   Filesystem::GenericUtf8PathString(path));
        }
    }

    return result;
}
} // namespace

WorldConfigValidationResult
GameSession::ValidateWorldConfig(const std::string& root_path,
                                 const std::string& worldType,
                                 const std::vector<std::filesystem::path>& required_assets,
                                 const std::stop_token& stop,
                                 const WorldgenContentRoots& content_roots) {
    auto result = ValidateWorldConfigInputs(root_path, worldType, required_assets);
    if (result.ok) {
        const TerrainPresetLoadResult preset = LoadTerrainPreset(
            result.preset_path, RuntimeRoot(root_path) / "data", content_roots, stop);
        if (!preset.ok) {
            for (const std::string& error : preset.errors) {
                AddValidationError(result, error);
            }
        }
    }

    return result;
}

bool GameSession::CreateWorld(const std::string& name,
                              const std::string& seed,
                              const std::string& worldType,
                              const std::string* customPresetJson) {
    return CreateWorld(name, seed, worldType, customPresetJson, TerrainPresetUse::NewWorld);
}

bool GameSession::CreateWorld(const std::string& name,
                              const std::string& seed,
                              const std::string& worldType,
                              const std::string* customPresetJson,
                              Persistence::CreatedWorldArtifacts& artifacts) {
    return CreateWorldInternal(
        name, seed, worldType, customPresetJson, false, &artifacts, TerrainPresetUse::NewWorld);
}

bool GameSession::CreateWorld(const std::string& name,
                              const std::string& seed,
                              const std::string& worldType,
                              const std::string* customPresetJson,
                              TerrainPresetUse presetUse,
                              const std::string& requiredPresetContentHash) {
    return CreateWorldInternal(name,
                               seed,
                               worldType,
                               customPresetJson,
                               false,
                               nullptr,
                               presetUse,
                               requiredPresetContentHash);
}

bool GameSession::CreateTransientWorld(const std::string& name,
                                       const std::string& seed,
                                       const std::string& worldType) {
    return CreateTransientWorld(name, seed, worldType, nullptr);
}

bool GameSession::CreateTransientWorld(const std::string& name,
                                       const std::string& seed,
                                       const std::string& worldType,
                                       const std::string* customPresetJson) {
    return CreateWorldInternal(
        name, seed, worldType, customPresetJson, true, nullptr, TerrainPresetUse::NewWorld);
}

std::shared_ptr<GameSession::WorldPreparation>
GameSession::PrepareWorldCreation(const WorldPreparationOptions& options,
                                  const std::string& name,
                                  const std::string& seed,
                                  const std::string& worldType,
                                  const std::string* customPresetJson,
                                  TerrainPresetUse presetUse,
                                  const std::string& requiredPresetContentHash,
                                  const std::stop_token& stop) {
    auto prepared = std::make_shared<WorldPreparation>();
    prepared->options = options;
    prepared->stop = stop;
    prepared->create = true;
    prepared->transient = options.transient_creation;
    if (stop.stop_requested())
        return prepared;
    if (!prepared->transient) {
        if (const char* error = Persistence::PublicationFilesystem::SaveVolumeError(
                options.save_root / "worlds/saves")) {
            prepared->error = error;
            return prepared;
        }
    }
    if (name.size() > Persistence::SavedInputLimits::kWorldNameBytes ||
        seed.size() > Persistence::SavedInputLimits::kWorldSeedBytes) {
        prepared->error =
            "Saved-input admission refused: world name or seed exceeds 4 KiB compatibility limit.";
        return prepared;
    }

    if (!options.job_system_available) {
        prepared->error = "JobSystem not set before creating world.";
        LUMINUMBRA_CORE_ERROR("{}", prepared->error);
        return prepared;
    }

    const WorldConfigValidationResult validation =
        ValidateWorldConfigInputs(options.root_path, worldType, options.required_assets);
    if (!validation.ok) {
        prepared->error =
            validation.errors.empty() ? "Invalid world configuration." : validation.errors.front();
        for (const std::string& error : validation.errors) {
            LUMINUMBRA_CORE_ERROR("World config validation failed: {}", error);
        }
        return prepared;
    }

    WorldMetadata metadata;
    metadata.name = name;
    metadata.seed = seed.empty() ? std::to_string(std::random_device{}()) : seed;
    metadata.seedConversionVersion = kSeedConversionVersion;
    metadata.resolvedSeed = StringToSeed(metadata.seed);
    metadata.terrainMesherRevision = World::MarchingCubes::kTerrainMesherRevision;
    metadata.worldType = worldType;
    metadata.worldId = options.transient_creation ? std::string{} : GenerateWorldId();
    metadata.creationTime = std::time(nullptr);
    metadata.spawnPoint = Vec3(0, 100, 0);

    nlohmann::json resolved;
    try {
        if (customPresetJson) {
            if (customPresetJson->size() > Persistence::SavedInputLimits::kPresetBytes ||
                !Persistence::SavedInputLimits::JsonDepthAllowed(*customPresetJson)) {
                prepared->error = "Saved-input admission refused: preset compatibility limit.";
                return prepared;
            }
            resolved = nlohmann::json::parse(*customPresetJson);
        } else {
            bool missing = false;
            if (!Persistence::ReadSavedJson(validation.preset_path,
                                            Persistence::SavedInputLimits::kPresetBytes,
                                            resolved,
                                            missing,
                                            false,
                                            nullptr,
                                            stop) ||
                missing) {
                prepared->error = "Could not read this world's preset.";
                return prepared;
            }
        }
        resolved = ResolveEffectivePreset(resolved, presetUse);
    } catch (const nlohmann::json::exception& error) {
        prepared->error = "Could not parse this world's preset: " + std::string(error.what());
        return prepared;
    }
    // Admit the exact compact encoding plus its trailing newline before any
    // directory creation, recursive preset validation or live-world replacement.
    std::string saved_preset_json;
    if (!Persistence::BoundedJsonDump(resolved,
                                      Persistence::SavedInputLimits::kPresetBytes - 1,
                                      saved_preset_json,
                                      -1,
                                      false)) {
        prepared->error = "Saved-input admission refused: preset compatibility limit.";
        return prepared;
    }
    // Validate dependencies only for the resolved preset that will run.
    // Both persisted and transient worlds adopt the parameters and identity of
    // these same resolved bytes. Explicit revision 1 remains authoritative.
    TerrainPresetLoadResult preset =
        luminumbra::ai::DistantPolicy::LoadSessionPreset(resolved,
                                                         RuntimeRoot(options.root_path) / "data",
                                                         options.active_regions,
                                                         prepared->policy,
                                                         stop,
                                                         options.content_roots);
    if (!preset.ok) {
        prepared->error = preset.errors.empty() ? "Invalid world preset." : preset.errors.front();
        for (const std::string& error : preset.errors) {
            LUMINUMBRA_CORE_ERROR("World preset load failed: {}", error);
        }
        return prepared;
    }
    // Use the identity of the dependency snapshot generation will adopt. A
    // replay preflight cannot admit dependency changes between resolution and boot.
    if (!requiredPresetContentHash.empty() &&
        preset.preset_content_hash != requiredPresetContentHash) {
        prepared->error = "This world's resolved preset content does not match the recording.";
        return prepared;
    }

    if (stop.stop_requested())
        return prepared;
    // Locate dry ground before creating files or displacing the active session.
    auto params = preset.params;
    ClampTerrainParams(params);
    Systems::SHIELD_WorldSystem sampler(
        nullptr, nullptr, params, static_cast<int>(metadata.resolvedSeed));
    const auto ground = World::TerrainSpawn(sampler);
    if (params.surface_sampling_revision >= Systems::kClimateTerrainRevision &&
        !World::ViableSpawn(sampler, ground.x, ground.z)) {
        prepared->error = "No dry walkable spawn within 1024 metres.";
        return prepared;
    }
    if (params.start.enabled &&
        params.surface_sampling_revision >= Systems::kClimateTerrainRevision) {
        // The preset asked for a landmark in sight. World creation goes on with the best start
        // the search found; say so, so a landscape that cannot give one is not silent.
        const auto choice = World::ChooseStart(sampler);
        if (!choice.met) {
            LUMINUMBRA_CORE_WARN("Landmark start not met ({} of {} rules, {} candidates{}): "
                                 "starting at the best candidate",
                                 choice.rank,
                                 World::kStartMaxRank,
                                 choice.candidates,
                                 choice.capped ? ", cap reached" : "");
        }
    }
    metadata.spawnPoint = Vec3(ground.x, ground.y + kSpawnEyeHeight, ground.z);
    prepared->metadata = std::move(metadata);
    prepared->preset = std::move(preset);
    prepared->preset_json = std::move(saved_preset_json);
    prepared->ready = true;
    return prepared;
}

bool GameSession::CreateWorldInternal(const std::string& name,
                                      const std::string& seed,
                                      const std::string& worldType,
                                      const std::string* customPresetJson,
                                      bool transient,
                                      Persistence::CreatedWorldArtifacts* artifacts,
                                      TerrainPresetUse presetUse,
                                      const std::string& requiredPresetContentHash) {
    auto options = CaptureWorldPreparationOptions();
    options.transient_creation = transient;
    auto prepared = PrepareWorldCreation(
        options, name, seed, worldType, customPresetJson, presetUse, requiredPresetContentHash);
    return AdoptPreparedWorld(prepared, artifacts);
}

bool GameSession::AdoptCreatedWorld(WorldPreparation& prepared,
                                    Persistence::CreatedWorldArtifacts* artifacts) {
    auto& metadata = prepared.metadata;
    auto& preset = prepared.preset;
    auto& saved_preset_json = prepared.preset_json;
    const bool transient = prepared.transient;
    if (!prepared.options.hunters_attack && !Hunters()) {
        m_worldOpenError = "Cannot set the hunter rule without the hunters module.";
        return false;
    }
    const auto worldPath = prepared.options.save_root / "worlds/saves" / metadata.worldId;
    if (!transient) {
        if (const char* error = Persistence::PublicationFilesystem::SaveVolumeError(worldPath)) {
            m_worldOpenError = error;
            return false;
        }
        try {
            Persistence::PublicationFilesystem::create_directories(worldPath.parent_path());
            if (artifacts)
                artifacts->create_root(worldPath);
            else if (!Persistence::PublicationFilesystem::create_directory(worldPath))
                throw std::runtime_error("Refusing to reuse an existing world save directory.");
        } catch (const std::exception& e) {
            m_worldOpenError = "Could not create world save directory: " + std::string(e.what());
            LUMINUMBRA_CORE_ERROR("{}", m_worldOpenError);
            return false;
        }
    }
    // Keep the same effective preset for persistent worlds and explicit transient snapshots.
    // Save inspection uses compact UTF-8 JSON; identity uses ASCII escapes of these choices.
    if (!transient) {
        const fs::path world_preset = worldPath / "preset.json";
        try {
            if (!Persistence::WorldSaveService::write_file_durably(
                    world_preset, saved_preset_json + "\n", nullptr, artifacts)) {
                m_worldOpenError = "Could not save this world's resolved preset.";
                return false;
            }
        } catch (const std::exception& error) {
            m_worldOpenError =
                "Could not save this world's resolved preset: " + std::string(error.what());
            return false;
        }
    }
    // Copies the immutable dependency snapshot with the identity's parameters.
    TerrainGenParams params = preset.params;
    ClampTerrainParams(params);

    const bool replacing_world = m_worldRevision > 0;
    ResetWorldSystems();
    // Replacing a live session world clears dynamic avatars from the previous world's plan.
    if (replacing_world && m_continuationOptions.body_plan &&
        !m_continuationOptions.body_plan->player.valid() &&
        !m_continuationOptions.body_plan->avatars.empty()) {
        auto fresh_plan =
            std::make_shared<body::ContinuationPlan>(*m_continuationOptions.body_plan);
        fresh_plan->avatars.clear();
        m_continuationOptions.body_plan = std::move(fresh_plan);
    }
    // Modules outlive the world, so their values from the previous one must go.
    RegisteredComponents().Restore(m_registry, {});
    if (auto* hunters = Hunters())
        hunters->SetAttackPlayers(prepared.options.hunters_attack);
    if (!m_activeRegionsEnabled)
        m_renderCalendar = WorldCalendar{};
    m_presetContentHash = preset.preset_content_hash;
    m_savedPresetJson = std::move(saved_preset_json);
    m_metadata = std::move(metadata);
    m_numericSeed = m_metadata.resolvedSeed;
    m_transientWorld = transient;
    m_restoredFrom.clear();
    m_physicsSystem = std::make_unique<Systems::PhysicsSystem>();
    m_physicsSystem->startup();

    const int world_seed = static_cast<int>(m_numericSeed);
    LUMINUMBRA_CORE_INFO("Loaded world preset '{}': height_offset={}, amplitude={}, caves={}",
                         m_metadata.worldType,
                         params.height_offset,
                         params.base_amplitude,
                         params.caves_enabled);

    // 1. Create the World System
    m_worldSystem =
        std::make_shared<Systems::SHIELD_WorldSystem>(m_jobSystem, nullptr, params, world_seed);
    // Creation already found the start; the live world reuses it instead of searching again.
    PinRecordedStart(*m_worldSystem, m_metadata.spawnPoint);
    if (m_groundCacheRegions)
        m_worldSystem->set_hydro_cache_regions(m_groundCacheRegions);
    // Physics borrows the world for procedural audio queries. Teardown detaches
    // this pointer before releasing the world's session services.
    m_physicsSystem->set_world_system(m_worldSystem.get());
    InstallRockField();
    if (!PublishGrownTrunks(GetSimulationTickCount()))
        throw std::runtime_error("Could not initialize plant collisions");
    LUMINUMBRA_CORE_INFO("World system initialized for seed {}.", world_seed);

    // 2. Create the Water System
    m_waterSystem = std::make_unique<Systems::WaterSystem>(m_jobSystem, m_worldSystem.get());
    LUMINUMBRA_CORE_INFO("Water system initialized.");

    // 3. Link them together
    m_worldSystem->SetWaterSystem(m_waterSystem.get());
    m_worldSystem->SetWaterHydrology(m_finiteHydrologyEnabled, 0, 0);
    LUMINUMBRA_CORE_INFO("World and water systems linked.");

    // sim.water_high_res: raise the solver to High BEFORE any chunk seeds
    // (explicit OFF = selected Medium = byte-identical).
    ApplyWaterResolutionWiring();

    // 4.  : the deterministic wind field. Pure function of the world
    //    seed (uses seed+11 for its base-direction noise); updated per tick.
    m_windFieldSystem = std::make_unique<Systems::WindFieldSystem>(world_seed);
    LUMINUMBRA_CORE_INFO("Wind field system initialized.");

    // 5.  : the deterministic weather core. Pure function of the world
    //    seed (uses seed+12 for its pressure/climate noise + storm schedule);
    //    updated per tick AFTER wind (advects storm cells by the wind grid).
    m_weatherSystem = std::move(prepared.loaded.weather_system);
    LUMINUMBRA_CORE_INFO("Weather system initialized.");

    // 6.: the deterministic Aether scalar field. Pure function of the
    //    world seed (uses seed+14 for its emission noise); updated per tick AFTER
    //    weather, advected by the wind grid. Feeds the world_hash `aether` slot.
    m_aetherFieldSystem = std::make_unique<Systems::AetherFieldSystem>(world_seed);
    LUMINUMBRA_CORE_INFO("Aether field system initialized.");

    // the stateful energy layer, constructed ONLY when
    // sim.aether_state opted in (explicit OFF -> null -> byte-identical).
    InitializeEnergyFieldState();

    const float terrain_height = m_metadata.spawnPoint.y - kSpawnEyeHeight;
    m_ambientFieldAnchor = m_metadata.spawnPoint;
    if (m_activeRegionsEnabled)
        m_activeRegionLedger.try_set_local_anchor(m_metadata.spawnPoint);
    AttachRegionEditObserver();
    InitializeScentField(m_metadata.spawnPoint);

    // Adopt the registry parsed from the bytes bound into the session identity.
    m_speciesTable = preset.params.worldgen_dependencies->species_table;
    m_distantPolicy = prepared.policy;
    if (m_distantPolicy && m_distantPolicy->Authored() &&
        !m_activeRegionLedger.bind_creature_content(m_distantPolicy->Identity())) {
        m_worldOpenError = "Cannot bind distant policy to region ledger.";
        return false;
    }

    // wire weather-driven rain into the water solver when the
    // owner opted in (sim.hydrology_weather via SetWeatherRainEnabled). Explicit OFF =
    // null pointer = byte-identical.
    ApplyWeatherRainWiring();

    LUMINUMBRA_CORE_INFO(
        "World created successfully: {} (ID: {})", m_metadata.name, m_metadata.worldId);
    LUMINUMBRA_CORE_INFO("Spawn point set to ({}, {}, {}) - terrain height: {}",
                         m_metadata.spawnPoint.x,
                         m_metadata.spawnPoint.y,
                         m_metadata.spawnPoint.z,
                         terrain_height);

    // Save world metadata
    if (m_activeRegionsEnabled)
        RestoreWorldClock(m_worldClock);
    // A player can leave before the first command tick. Publish the chosen rule
    // with the first metadata, using the same components as a later snapshot.
    std::string initial_components;
    if (!transient && !prepared.options.hunters_attack &&
        !RegisteredComponents().Encode(
            m_registry, ComponentScope::All, initial_components, m_worldOpenError))
        return false;
    // Systems, clock and identity are coherent; allow the initial metadata save.
    m_worldUsable = true;
    if (!transient &&
        !SaveWorldMetadataTo(GetWorldSaveDir(), artifacts, nullptr, initial_components)) {
        m_worldUsable = false;
        m_worldOpenError = "Could not save the new world's metadata.";
        LUMINUMBRA_CORE_ERROR("{}", m_worldOpenError);
        return false;
    }
    return true;
}

bool GameSession::LoadWorld(const std::string& worldId) {
    DrainAutosave();
    if (FoliageStep::LoadPending(*this) || !IsSimulationTickBoundary())
        return false;
    return AdoptWorldLoad(PrepareWorldLoad(CaptureWorldPreparationOptions(), worldId));
}

bool GameSession::LoadWorldFrom(const std::string& worldId, const fs::path& save_root) {
    DrainAutosave();
    if (FoliageStep::LoadPending(*this) || !IsSimulationTickBoundary())
        return false;
    auto options = CaptureWorldPreparationOptions();
    options.save_root = save_root;
    return AdoptWorldLoad(PrepareWorldLoad(options, worldId));
}

bool GameSession::AdoptWorldLoad(const std::shared_ptr<WorldPreparation>& prepared) {
    auto& plan = m_continuationOptions.body_plan;
    if (!prepared || !prepared->ready || !plan || !plan->takes_saved_avatars)
        return AdoptPreparedWorld(prepared);
    const auto previous = std::exchange(plan, prepared->options.body_plan);
    if (AdoptPreparedWorld(prepared))
        return true;
    plan = previous;
    return false;
}

std::shared_ptr<GameSession::WorldPreparation>
GameSession::PrepareWorldLoad(const WorldPreparationOptions& options,
                              const std::string& worldId,
                              const std::stop_token& stop) {
    const Persistence::SavedJsonReadScope json_reads;
    const Persistence::WorldSaveService::WorldReadScope chunk_reads;
    auto prepared = std::make_shared<WorldPreparation>();
    prepared->options = options;
    prepared->stop = stop;
    if (stop.stop_requested())
        return prepared;
    auto saved =
        Persistence::InspectSavedWorld(options.save_root,
                                       RuntimeRoot(options.root_path),
                                       worldId,
                                       stop,
                                       Persistence::SavedWorldValidation::DeferredToPreparation);
    if (saved.pending_recovery && saved.error.empty()) {
        const Persistence::WorldSaveService::SaveOwnership ownership;
        std::vector<std::string> errors;
        if (Persistence::recover_pending_journal(options.save_root / "worlds/saves" / worldId,
                                                 &errors) == Persistence::RecoveryOutcome::Failed) {
            prepared->error = errors.empty()
                                  ? "World unavailable: interrupted save recovery failed."
                                  : errors.front();
            return prepared;
        }
        saved = Persistence::InspectSavedWorld(
            options.save_root,
            RuntimeRoot(options.root_path),
            worldId,
            stop,
            Persistence::SavedWorldValidation::DeferredToPreparation);
        if (saved.pending_recovery && saved.error.empty())
            saved.error = "World unavailable: snapshot recovery is pending.";
    }
    // Refusals ahead of preparation's validation still report saved-world damage first.
    const auto refuse_before_validation = [&](const std::string& message) {
        const auto validated =
            Persistence::InspectSavedWorld(options.save_root,
                                           RuntimeRoot(options.root_path),
                                           worldId,
                                           stop,
                                           Persistence::SavedWorldValidation::Complete);
        prepared->error = validated.error.empty() ? message : validated.error;
    };
    prepared->error = saved.error;
    if (prepared->error.empty() && saved.requires_active_regions && !options.active_regions)
        refuse_before_validation(
            "Incompatible configuration: this world requires sim.active_regions.");
    if (prepared->error.empty() && saved.metadata.rockKit != 0 && options.rock_kit_required &&
        !options.rock_fields)
        refuse_before_validation(
            "This world has kit rocks, but no kit with rocks is installed here. Install the "
            "content packs of its players with tools/assets/acquire.py.");
    if (!prepared->error.empty()) {
        LUMINUMBRA_CORE_ERROR("World open refused: {}", prepared->error);
        return prepared;
    }
    if (!options.job_system_available) {
        refuse_before_validation("JobSystem not set before loading world.");
        return prepared;
    }
    for (const auto& asset : options.required_assets) {
        if (!fs::exists(RuntimeRoot(options.root_path) / asset)) {
            refuse_before_validation("Missing required runtime asset: " +
                                     Filesystem::GenericUtf8PathString(asset));
            return prepared;
        }
    }
    const fs::path worldPath = options.save_root / "worlds/saves" / worldId;
    // Generate from the same canonical bytes whose saved identity was verified.
    TerrainPresetLoadResult preset =
        luminumbra::ai::DistantPolicy::LoadSessionPreset(nlohmann::json::parse(saved.preset_json),
                                                         RuntimeRoot(options.root_path) / "data",
                                                         options.active_regions,
                                                         prepared->policy,
                                                         stop,
                                                         options.content_roots);
    if (!preset.ok) {
        prepared->error = preset.errors.empty() ? "Invalid world preset." : preset.errors.front();
        for (const std::string& error : preset.errors) {
            LUMINUMBRA_CORE_ERROR("World preset load failed: {}", error);
        }
        return prepared;
    }
    // Resolve the same terrain-bounded wanted set before reading any chunks. Worker
    // preparation owns its sampler and never reads a live session or starts jobs.
    prepared->world_seed = static_cast<int>(saved.metadata.seedConversionVersion == 0
                                                ? ResolveWorldSeed(saved.metadata.seed, 0)
                                                : saved.metadata.resolvedSeed);
    auto state_options = options;
    state_options.owner_world_seed = static_cast<std::uint32_t>(prepared->world_seed);
    if (options.owner_continuation) {
        auto params = std::make_shared<TerrainGenParams>(preset.params);
        ClampTerrainParams(*params);
        state_options.owner_terrain = std::move(params);
    }
    if (saved.has_spawn_point)
        state_options.owner_spawn_point = saved.metadata.spawnPoint;
    state_options.owner_preset_identity = preset.preset_content_hash.substr(0, 16);
    if (options.body_plan)
        state_options.saved_preset_checksum = Persistence::StableChecksum(saved.preset_json);
    if (options.body_plan && options.body_plan->takes_saved_avatars) {
        if (!ReadSavedBodyPlan(
                worldPath, *options.body_plan, state_options.body_plan, prepared->error))
            return prepared;
        prepared->options.body_plan = state_options.body_plan;
    }
    if (options.active_regions) {
        TerrainGenParams params = preset.params;
        ClampTerrainParams(params);
        const Systems::SHIELD_WorldSystem sampler(nullptr, nullptr, params, prepared->world_seed);
        const Vec3 spawn =
            saved.has_spawn_point
                ? saved.metadata.spawnPoint
                : Vec3(8.0f, sampler.GetTerrainHeightAt(8.0f, 8.0f) + kSpawnEyeHeight, 8.0f);
        state_options.energy_anchor = spawn;
        state_options.wanted_chunks = sampler.GetInitialChunkLoadList(spawn);
        prepared->initial_chunks = state_options.wanted_chunks;
    }
    // Validate all refusing state readers before replacing the live world.
    auto& loaded = prepared->loaded;
    if (!ReadPreparedWorldState(worldPath, state_options, loaded, prepared->error, true, stop))
        return prepared;

    if (stop.stop_requested())
        return prepared;
    prepared->metadata = saved.metadata;
    prepared->has_spawn_point = saved.has_spawn_point;
    prepared->preset_json = saved.preset_json;
    prepared->preset = std::move(preset);
    prepared->ready = true;
    return prepared;
}

std::shared_ptr<GameSession::WorldPreparation>
GameSession::PrepareWorldState(const WorldPreparationOptions& options,
                               const fs::path& save_directory,
                               const std::stop_token& stop) {
    auto prepared = std::make_shared<WorldPreparation>();
    prepared->options = options;
    prepared->stop = stop;
    prepared->state_only = true;
    prepared->state_directory = save_directory;
    if (save_directory.empty()) {
        prepared->error = "World state directory is empty.";
        return prepared;
    }
    prepared->ready = ReadPreparedWorldState(
        save_directory, options, prepared->loaded, prepared->error, false, stop);
    return prepared;
}

void GameSession::InstallRockField() {
    if (m_sceneSolidSource) {
        m_worldSystem->set_scene_solids(m_sceneSolidSource(*m_worldSystem));
        m_grownTrunks.Observe(m_registry);
    }
    if (!m_rockFieldSource)
        return;
    m_worldSystem->set_rock_field(m_rockFieldSource(*m_worldSystem));
    // A world keeps the record of its kit when it is opened without one.
    if (const auto digest = m_worldSystem->rock_field_digest(); digest != 0)
        m_metadata.rockKit = digest;
}

bool GameSession::PlantCollisionsSettled() const {
    const auto* solids = m_worldSystem ? m_worldSystem->scene_solids() : nullptr;
    return !solids || (m_plantScanShared && m_grownTrunks.Current(*solids)) ||
           m_grownTrunks.Matches(m_registry, *solids);
}

bool GameSession::PreparePlantCollisions() {
    if (m_regionFault)
        return false;
    const auto* solids = m_worldSystem ? m_worldSystem->scene_solids() : nullptr;
    if (!solids || (m_plantScanShared && m_grownTrunks.Current(*solids)))
        return true;
    const auto& current = m_simulationSchedule->current;
    const auto completed = current.depth ? current.tick : GetSimulationTickCount();
    if (m_registryExposed && !m_plantScanShared)
        m_grownTrunks.RequireScan();
    if (!PublishGrownTrunks(completed))
        return false;
    m_plantScanShared = m_plantScopeDepth != 0 && current.depth == 0;
    return true;
}

bool GameSession::PublishGrownTrunks(std::optional<std::uint64_t> completed_tick) {
    auto* solids = m_worldSystem ? m_worldSystem->scene_solids() : nullptr;
    if (!solids)
        return true;
    const auto previous = solids->grown_revision();
    const auto refresh = [&]() {
        try {
            m_grownTrunks.Flush(m_registry, *solids);
            return !m_physicsSystem || m_physicsSystem->refresh_grown_collisions();
        } catch (...) {
            return false;
        }
    };
    if (!refresh()) {
        // Only an unspent tick with the entire old scene intact is safe to defer.
        if (completed_tick && solids->grown_revision() == previous)
            return false;
        if (!refresh()) {
            // The registry or scene has already committed. No consumer, save, hash or join
            // may publish this world, even if an unrelated fault was already latched.
            m_worldUsable = false;
            const auto tick = completed_tick.value_or(m_simulationSchedule->current.tick);
            LatchRegionFault(tick, "Plant collision publication failed");
            return false;
        }
    }
    if (solids->grown_revision() != previous) {
        for (const auto& module : m_simulationSchedule->session_modules)
            if (module.grown_changed)
                module.grown_changed(module.state, solids->grown_change());
    }
    return true;
}

Vec3 GameSession::SpawnClearOfRocks(const Vec3& spawn) const {
    if (!m_worldSystem)
        return spawn;
    // A saved anchor is the standing eye. A new spawn is a little higher.
    constexpr float kStandingEye = 1.8f * 0.95f;
    const auto ground = World::GroundClearOfRocks(*m_worldSystem, spawn - Vec3(0, kStandingEye, 0));
    return ground ? *ground + Vec3(0, kSpawnEyeHeight, 0) : spawn;
}

std::uint64_t GameSession::RockKitDigest() const {
    if (!m_worldSystem)
        return 0;
    const auto* solids = m_worldSystem->scene_solids();
    return World::SolidKitDigest(m_worldSystem->rock_field_digest(),
                                 solids ? solids->trunk_kit_digest() : 0);
}

bool GameSession::AdoptLoadedWorld(WorldPreparation& prepared) {
    auto& saved = prepared;
    auto& preset = prepared.preset;
    auto& loaded = prepared.loaded;
    const auto worldPath = prepared.options.save_root / "worlds/saves" / prepared.metadata.worldId;
    TerrainGenParams params = preset.params;
    ClampTerrainParams(params);
    const int world_seed = prepared.world_seed;
    ResetWorldSystems();
    m_presetContentHash = preset.preset_content_hash;
    m_savedPresetJson = std::move(saved.preset_json);
    m_metadata = saved.metadata;
    m_numericSeed = static_cast<std::uint32_t>(prepared.world_seed);
    m_renderCalendar = loaded.render_calendar;
    if (m_activeRegionsEnabled) {
        m_worldClock = loaded.clock;
        m_simulationClock.reset(m_worldClock.tick());
    }
    m_transientWorld = false;
    // Initialize Physics System after config and preset validation passes.
    m_physicsSystem = std::make_unique<Systems::PhysicsSystem>();
    m_physicsSystem->startup();

    m_worldSystem =
        std::make_shared<Systems::SHIELD_WorldSystem>(m_jobSystem, nullptr, params, world_seed);
    // A saved world keeps the start it was saved with, whatever the search does today.
    PinRecordedStart(*m_worldSystem,
                     saved.has_spawn_point ? std::optional<Luminumbra::Vec3>(m_metadata.spawnPoint)
                                           : std::nullopt);
    if (m_groundCacheRegions)
        m_worldSystem->set_hydro_cache_regions(m_groundCacheRegions);
    // Physics borrows the world for procedural audio queries. Teardown detaches
    // this pointer before releasing the world's session services.
    m_physicsSystem->set_world_system(m_worldSystem.get());
    InstallRockField();
    m_waterSystem = std::make_unique<Systems::WaterSystem>(m_jobSystem, m_worldSystem.get());
    m_worldSystem->SetWaterSystem(m_waterSystem.get());
    m_worldSystem->SetWaterHydrology(m_finiteHydrologyEnabled, 0, 0);

    // sim.water_high_res: raise the solver to High BEFORE any chunk is adopted
    // or seeded (explicit OFF = selected Medium = byte-identical). A loaded save
    // at another resolution migrates in LoadWorldStateFrom's boot pass.
    ApplyWaterResolutionWiring();

    // The legacy path starts at zero. Active-region clocks restore the ambient
    // fields at the saved absolute tick in LoadWorldStateFrom, before any tick.
    m_windFieldSystem = std::make_unique<Systems::WindFieldSystem>(world_seed);
    m_weatherSystem = std::make_unique<Systems::WeatherSystem>(world_seed);
    m_weatherSystem->LockSchedule(); // schedules install only through PrepareWeatherSystem
    m_aetherFieldSystem = std::make_unique<Systems::AetherFieldSystem>(world_seed);

    // unlike the re-derivable trio above, the stateful
    // energy layer is AUTHORITATIVE state — when enabled, a persisted record
    // restores it (epoch-rebased onto the session clock); an absent
    // record is all-zeros by contract. OFF -> null -> byte-identical.
    InitializeEnergyFieldState();

    // Legacy saves without a persisted spawnPoint: derive it from terrain
    // height exactly like CreateWorld does (pure function of seed/params).
    if (!saved.has_spawn_point) {
        const float spawn_x = 8.0f;
        const float spawn_z = 8.0f;
        const float terrain_height = m_worldSystem->GetTerrainHeightAt(spawn_x, spawn_z);
        m_metadata.spawnPoint = Vec3(spawn_x, terrain_height + kSpawnEyeHeight, spawn_z);
    }
    InitializeScentField(m_metadata.spawnPoint);

    // Saved worlds adopt the same captured session content as new worlds.
    m_speciesTable = preset.params.worldgen_dependencies->species_table;
    m_distantPolicy = prepared.policy;

    // same weather-rain wiring as CreateWorld (explicit OFF = no-op).
    ApplyWeatherRainWiring();

    m_worldOpenError.clear();
    AttachRegionEditObserver();
    AdoptWorldStateFrom(worldPath, loaded);
    m_preparedInitialChunks = std::move(prepared.initial_chunks);
    // The save may be older than the kit that put a rock here.
    if (SpawnClearOfRocks(m_metadata.spawnPoint) != m_metadata.spawnPoint)
        SetSpawnPoint(m_metadata.spawnPoint);
    m_worldUsable = true;
    LUMINUMBRA_CORE_INFO("World loaded successfully: {}", m_metadata.name);
    return true;
}

namespace {
bool RefuseWorldSave(std::string_view reason, std::span<const std::string> errors = {}) {
    std::string message(reason);
    for (const auto& error : errors) {
        message += ' ';
        message += error;
    }
    std::ranges::replace(message, '\n', ' ');
    std::ranges::replace(message, '\r', ' ');
    LUMINUMBRA_CORE_ERROR("World save refused ({})", message);
    return false;
}
} // namespace

bool GameSession::ClockConfigurationCompatible(const fs::path& save_dir, bool regions) {
    // An interrupted save may have left uncommitted clock-bearing metadata: recover before reading
    // the clock so the compatibility verdict describes the committed snapshot.
    // Never during a live transaction on this directory (its journal is the active one), and
    // never for an empty destination (a relative join would resolve against the cwd).
    std::vector<std::string> recovery_errors;
    if (!save_dir.empty() && !Persistence::SaveTransaction::active_for(save_dir) &&
        Persistence::recover_pending_journal(save_dir, &recovery_errors) ==
            Persistence::RecoveryOutcome::Failed) {
        return RefuseWorldSave("journal recovery failed", recovery_errors);
    }
    WorldClock clock;
    bool required = false;
    std::optional<WorldCalendar> render_calendar;
    if (!Persistence::WorldSaveService::read_clock_metadata(
            save_dir, clock, required, &recovery_errors, nullptr, &render_calendar))
        return RefuseWorldSave("cannot read the destination clock", recovery_errors);
    if (required && !regions)
        return RefuseWorldSave("the destination requires active regions");
    return true;
}

void GameSession::RunRegionScheduler(std::uint64_t current_tick) {
    if (m_activeRegionsEnabled && !m_regionFault) {
        if (m_worldSystem)
            m_worldSystem->note_persistence_tick(static_cast<std::int64_t>(current_tick));
        const auto anchors =
            m_replicatedSimulationAnchors
                ? std::optional<std::span<const Vec3>>(*m_replicatedSimulationAnchors)
                : std::nullopt;
        // Built lazily on the first probe call of this tick.
        std::optional<std::set<RegionKey>> owned_regions;
        std::optional<Persistence::RegionDigestOperation> digest_operation;
        try {
            // Publish the representative at the counted boundary, not during
            // host preflight or restored boot. A refused preparation and a
            // save/reopen checkpoint must retain the last committed anchor.
            if (m_pendingLocalSimulationAnchor) {
                m_activeRegionLedger.set_local_anchor(*m_pendingLocalSimulationAnchor);
                m_pendingLocalSimulationAnchor.reset();
            }
            if (SimulationHostIntegrationEnabled() && m_replicatedSimulationAnchors &&
                !m_replicatedSimulationAnchors->empty() &&
                ActiveRegionLedger::valid_anchor(m_replicatedSimulationAnchors->front())) {
                m_activeRegionLedger.set_local_anchor(m_replicatedSimulationAnchors->front());
            }
            m_activeRegionLedger.collect_activations(m_distantPolicy &&
                                                     m_distantPolicy->Founders().has_value());
            m_regionSchedule = m_activeRegionLedger.schedule(
                m_worldClock,
                anchors,
                m_regionWork,
                [this, &digest_operation](RegionKey key) {
                    const auto directory = m_regionDurableDirectory.empty()
                                               ? GetWorldSaveDir()
                                               : m_regionDurableDirectory;
                    auto inputs = m_worldSystem ? m_worldSystem->region_digest_inputs(key.x, key.z)
                                                : Persistence::RegionDigestInputs{};
                    inputs.require_index = m_regionRequiresIndex;
                    const FrozenAuthority authority{m_activeRegionLedger,
                                                    m_groundObjects,
                                                    m_fieldPages,
                                                    m_energyFieldState.get()};
                    const auto creatures =
                        std::binary_search(m_creatureOwners.begin(), m_creatureOwners.end(), key)
                            ? luminumbra::ai::CreatureRegionProjection(m_registry, key)
                            : std::string{};
                    authority.Project(key, inputs, creatures);
                    std::uint64_t digest = 0;
                    RunWorkerBoundary(m_jobSystem, "region-freeze-digest", [&] {
                        if (!digest_operation) {
                            digest_operation.emplace(directory, m_regionRequiresIndex);
                        }
                        digest = digest_operation->digest(key, inputs);
                    });
                    return digest;
                },
                [this, &owned_regions](RegionKey key) {
                    if (m_groundObjects.owns_region(key) || m_fieldPages.owns_region(key) ||
                        (m_energyFieldState && m_energyFieldState->OwnsRegion(key)))
                        return true;
                    if (!owned_regions) {
                        owned_regions.emplace();
                        for (const auto& entry : m_regionWork)
                            owned_regions->insert(entry.key);
                        const auto plants =
                            m_registry.view<const Luminumbra::Components::PlantTag,
                                            const Luminumbra::Components::PlantRegionComponent>();
                        for (const auto entity : plants) {
                            const auto& owner =
                                plants.get<const Luminumbra::Components::PlantRegionComponent>(
                                    entity);
                            owned_regions->insert({owner.owner_x, owner.owner_z});
                        }
                        // Durable owners already set populated. Legacy live creatures
                        // still protect their region without acquiring a persistent id.
                        for (const auto entity :
                             m_registry.view<const Components::CreatureComponent,
                                             const Components::TransformComponent>()) {
                            const auto& position =
                                m_registry.get<Components::TransformComponent>(entity).position;
                            if (ActiveRegionLedger::valid_anchor(position))
                                owned_regions->insert(ActiveRegionLedger::region_at(position));
                        }
                    }
                    // Proximity and edits are already protected by the ledger.
                    // Streamed chunks can differ between otherwise identical peers.
                    return owned_regions->contains(key);
                });
            m_scentDueCacheValid = false;
            m_regionWork.clear();
        } catch (const std::exception& error) {
            LatchRegionFault(current_tick, error.what());
        }
    }
    using luminumbra::simulation::SimWork;
    m_simBudgetTelemetry.RecordWork(SimWork::ActiveRegionRecords,
                                    current_tick,
                                    m_activeRegionsEnabled ? m_regionSchedule.ledger_records : 0);
    m_simBudgetTelemetry.RecordWork(SimWork::ActiveRegionDue,
                                    current_tick,
                                    m_activeRegionsEnabled ? m_regionSchedule.due.size() : 0);
}

namespace {

// A game-hour storm moves about 1e-4 m per tick, below the float32 spacing of its centre far
// from the origin, so plain float addition rounds the step away and the storm stops. Resolve the
// step in binary64 instead. When the float result can still represent the step, keep the plain
// float sum. Otherwise move one float step with probability |step| / spacing, drawn from a
// deterministic per-tick unit in [0, 1). The expected travel matches velocity * time, nothing is
// persisted beyond the float centre, and every platform draws the same bits.
float AdvanceStormAxis(float position, float velocity, float dither) {
    const float plain = position + velocity * (1.0f / 30.0f);
    const double step = static_cast<double>(velocity) / 30.0;
    if (!std::isfinite(plain) || step == 0.0 || !std::isfinite(step))
        return plain;
    const float toward = step > 0.0 ? std::numeric_limits<float>::infinity()
                                    : -std::numeric_limits<float>::infinity();
    const float neighbour = std::nextafter(position, toward);
    const double spacing = std::abs(static_cast<double>(neighbour) - static_cast<double>(position));
    if (!std::isfinite(spacing) || spacing == 0.0 || std::abs(step) >= spacing)
        return plain;
    return static_cast<double>(dither) < std::abs(step) / spacing ? neighbour : position;
}

float ClampProceduralStormComponent(float value) {
    // Ambient replay permits finite centres outside the regional domain. Seal them only
    // at handover, preserving in-domain bits; non-finite centres remain malformed state.
    if (!std::isfinite(value))
        throw std::invalid_argument("Invalid simulation anchor");
    if (value < -16777216.0f)
        return -16777216.0f;
    if (value >= 16777216.0f)
        return 16777215.0f;
    return value;
}

bool HasDueWeatherBoundary(RegionKey owner,
                           const FieldPageState& fields,
                           const std::map<RegionKey, ActiveRegionRecord>& records,
                           const std::set<RegionKey>& scheduled_due,
                           std::uint64_t tick,
                           std::size_t& visits) {
    const auto source = records.find(owner);
    const auto* weather = fields.owner_weather(owner);
    if (source == records.end() || source->second.state == RegionState::Frozen || !weather) {
        return false;
    }
    for (const auto& storm : weather->storms) {
        ++visits;
        const float x = std::bit_cast<float>(storm.center_x) +
                        std::bit_cast<float>(storm.velocity_x) * (1.0f / 30.0f);
        const float z = std::bit_cast<float>(storm.center_z) +
                        std::bit_cast<float>(storm.velocity_z) * (1.0f / 30.0f);
        if (!std::isfinite(x) || !std::isfinite(z) || x < -16777216.0f || x >= 16777216.0f ||
            z < -16777216.0f || z >= 16777216.0f) {
            continue;
        }
        const RegionKey target{
            static_cast<std::int32_t>(std::floor(static_cast<double>(x) / 512.0)),
            static_cast<std::int32_t>(std::floor(static_cast<double>(z) / 512.0))};
        if (target == owner || !scheduled_due.contains(target)) {
            continue;
        }
        auto shift = source->second.cadence_shift;
        bool eligible = true;
        for (const auto witness :
             {target, RegionKey{target.x, owner.z}, RegionKey{owner.x, target.z}}) {
            const auto record = records.find(witness);
            if (record == records.end() || record->second.state == RegionState::Frozen) {
                eligible = false;
                break;
            }
            shift = std::max(shift, record->second.cadence_shift);
        }
        if (eligible && shift < 63 && (tick & ((std::uint64_t{1} << shift) - 1)) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

std::optional<FieldPageState> GameSession::PrepareScheduledFieldPages(std::uint64_t tick) {
    m_regionalFieldActivationVisits = 0;
    m_regionalWeatherParticipating = false;
    m_regionalWeatherProjectionCount = 0;
    m_regionalWeatherScanCount = 0;
    m_regionalWeatherScheduleVisits = 0;
    m_regionalWeatherProjectionVisitCount = 0;
    if (!m_activeRegionsEnabled || !m_worldSystem)
        return std::nullopt;
    m_foliageStep->storm_handover_owners.clear();
    if (!m_activeRegionLedger.prepare_owner_adoption({}))
        throw std::runtime_error("Regional weather owner reset refused");
    const auto& records = m_activeRegionLedger.records();
    const auto refresh_boundary = [this](RegionKey changed) {
        // Stored velocity is capped at 32 m/s, so only immediate neighbours can target it.
        for (std::int32_t dz = -1; dz <= 1; ++dz) {
            for (std::int32_t dx = -1; dx <= 1; ++dx) {
                const RegionKey owner{changed.x + dx, changed.z + dz};
                UpdateRegionalWeatherBoundaryOwner(owner, m_fieldPages);
            }
        }
    };
    for (const auto& transition : m_regionSchedule.transitions) {
        refresh_boundary(transition.key);
    }
    const auto& due = m_regionSchedule.due;
    for (const auto owner : due) {
        // Newly admitted active records have no state transition. Admissions can occur at
        // the preceding event boundary or while scheduling the current tick's anchors.
        const auto found = records.find(owner);
        if (found != records.end() && found->second.first_active >= tick - 1) {
            refresh_boundary(owner);
        }
    }
    const bool weather_due = std::any_of(due.begin(), due.end(), [this](RegionKey owner) {
        return m_fieldPages.owns_weather(owner);
    });
    const bool boundary_due = [&] {
        std::set<RegionKey> scheduled_due;
        for (const auto& [shift, owners] : m_regionalWeatherBoundaryOwners) {
            if (due.empty() || shift >= 63 || (tick & ((std::uint64_t{1} << shift) - 1)) != 0) {
                continue;
            }
            if (scheduled_due.empty()) {
                scheduled_due.insert(due.begin(), due.end());
            }
            for (const auto owner : owners) {
                if (HasDueWeatherBoundary(owner,
                                          m_fieldPages,
                                          records,
                                          scheduled_due,
                                          tick,
                                          m_regionalWeatherScanCount)) {
                    return true;
                }
            }
        }
        return false;
    }();
    if (due.empty() && m_fieldPages.page_count() == 0 && !weather_due && !boundary_due)
        return std::nullopt;
    std::set<RegionKey> page_owners(due.begin(), due.end());
    for (const auto& [shift, owners] : m_regionalAmbientOwners) {
        if (shift < 63 && (tick & ((std::uint64_t{1} << shift) - 1)) == 0) {
            page_owners.insert(owners.begin(), owners.end());
        }
    }
    const std::vector<RegionKey> page_participants(page_owners.begin(), page_owners.end());
    // The candidate holds only the participating pages, so a tick copies a bounded snapshot rather
    // than the whole store. The live state stays untouched even if a later consumer or work
    // publication fails, so it also serves as the sealed input; publication exchanges page nodes
    // without allocating.
    auto next = m_fieldPages.scheduled_candidate(page_participants, m_scheduledFieldBuffers);
    if (due.empty() && next.page_count() == 0 && !weather_due && !boundary_due)
        return std::nullopt;
    const auto seed = static_cast<std::uint64_t>(m_numericSeed);
    std::map<RegionKey, std::uint64_t> activation_work;
    // The schedule bounds this pass. Each owner has at most 22 x 22 ambient cells;
    // activation checks the combined live/staged page cap before allocating its nodes.
    for (const auto owner : due) {
        ++m_regionalFieldActivationVisits;
        const auto found = records.find(owner);
        if (found == records.end() || found->second.state == RegionState::Frozen)
            continue;
        const auto initialized = m_fieldPages.owned_initialized_cells(owner);
        if (initialized == FieldPageState::owned_cells(owner))
            continue; // Fully seeded already; activation only ever adds cells.
        if (!next.activate_region(owner, seed, tick))
            throw std::runtime_error("Regional ambient activation refused");
        const auto added = next.owned_initialized_cells(owner) - initialized;
        if (added != 0)
            activation_work.emplace(owner, added);
    }
    auto work =
        next.step_scheduled(records, due, seed, tick, m_fieldPages, m_scheduledFieldBuffers);
    for (const auto& [owner, updates] : activation_work)
        work[owner] += updates;
    // A shared physical page can contain only frozen cells. It contributes no candidate work.
    if (work.empty() && !weather_due && !boundary_due)
        return std::nullopt;
    m_regionalWeatherParticipating = true;
    next.begin_weather_update(m_fieldPages);
    if (!m_fieldPages.has_ambient())
        StageProceduralStorms(next, tick);
    for (const auto& [owner, updates] : work)
        m_regionCompletedWork.push_back(RegionWork{owner, 0, 0, 0, updates});
    return next;
}

void GameSession::StageProceduralStorms(FieldPageState& fields, std::uint64_t tick) {
    if (!m_weatherSystem || m_weatherSchedule)
        return;
    const auto& storms = m_weatherSystem->StormCells();
    if (storms.size() > static_cast<std::size_t>(Systems::kMaxStormCells))
        throw std::runtime_error("Procedural storm admission refused");
    m_regionalWeatherScanCount += storms.size();
    // Handover runs once, before binding the first ambient candidate. Both the scan
    // and owner storage are bounded by the existing 16-cell procedural storm cap.
    std::vector<RegionKey> owners;
    owners.reserve(storms.size());
    for (const auto& storm : storms) {
        if (storm.spawn_tick >= tick || tick - 1 - storm.spawn_tick >= storm.lifetime_ticks)
            throw std::runtime_error("Procedural storm age refused");
        const float x = ClampProceduralStormComponent(storm.center_world.x);
        const float z = ClampProceduralStormComponent(storm.center_world.y);
        const auto owner = ActiveRegionLedger::region_at(Vec3(x, 0.0f, z));
        fields.stage_weather_owner(owner).storms.push_back(
            {owner,
             std::bit_cast<std::uint32_t>(x),
             std::bit_cast<std::uint32_t>(z),
             std::bit_cast<std::uint32_t>(storm.velocity.x),
             std::bit_cast<std::uint32_t>(storm.velocity.y),
             std::bit_cast<std::uint32_t>(storm.intensity),
             storm.spawn_tick,
             storm.lifetime_ticks,
             storm.seed_salt,
             static_cast<std::uint32_t>(tick - 1 - storm.spawn_tick)});
        owners.push_back(owner);
    }
    std::sort(owners.begin(), owners.end());
    owners.erase(std::unique(owners.begin(), owners.end()), owners.end());
    if (!fields.prepare_weather_update())
        throw std::runtime_error("Procedural storm state admission refused");
    m_regionalWeatherScanCount += fields.weather_validation_visits();
    if (!m_activeRegionLedger.prepare_owner_adoption(owners))
        throw std::runtime_error("Procedural storm owner admission refused");
    // Retain the bounded handover keys for preflight. Only published records
    // supply cadence and history, and publication itself stays allocation-free.
    m_foliageStep->storm_handover_owners = std::move(owners);
    // The completed tick's strikes have already been delivered. The first regional
    // tick schedules only its own strikes, using each adopted storm's active age.
}

GameSession::RegionalEnergyStep* GameSession::AdvanceEnergy(std::uint64_t tick) {
    if (!m_energyFieldState)
        return nullptr;
    if (!m_activeRegionsEnabled) {
        const int x =
            static_cast<int>(std::floor(m_metadata.spawnPoint.x / Systems::kAetherCellSizeM));
        const int z =
            static_cast<int>(std::floor(m_metadata.spawnPoint.z / Systems::kAetherCellSizeM));
        m_energyFieldState->SetAnchorCell(x, z);
        Systems::GatherFieldEmitterDeposits(m_registry, *m_energyFieldState);
        m_energyFieldState->Tick(tick);
        return nullptr;
    }
    if (!m_regionalEnergyStep)
        m_regionalEnergyStep = std::make_unique<RegionalEnergyStep>();
    auto& step = *m_regionalEnergyStep;
    auto& input = step.transaction.deposits(m_energyFieldState->channels());
    step.due.assign(m_regionSchedule.due.begin(), m_regionSchedule.due.end());
    std::sort(step.due.begin(), step.due.end());
    try {
        // A refused batch (malformed emitter or over-budget roster) is a scheduler fault, not
        // a silent skip: the energy ages must not advance without the emitter input.
        if (!Systems::GatherRegionalFieldEmitterDeposits(
                 m_registry,
                 input,
                 m_activeRegionLedger.records(),
                 true,
                 m_energyFieldState->regional_deposit_capacity(),
                 m_registry.ctx().find<luminumbra::ai::CreatureTickAdmission>())
                 .accepted)
            throw std::runtime_error("Regional energy emitter batch refused");
        if (!m_energyFieldState->BeginRegionalTick(
                tick, m_activeRegionLedger, step.due, step.transaction))
            throw std::runtime_error("Regional energy tick refused");
        const auto work = step.transaction.work();
        m_regionCompletedWork.insert(m_regionCompletedWork.end(), work.begin(), work.end());
    } catch (...) {
        step.transaction.rollback();
        throw;
    }
    return &step;
}

void GameSession::PublishRegionConsumers(FieldPageState* fields,
                                         RegionalEnergyStep* energy,
                                         bool defer_water_authority) {
    static_assert(std::is_nothrow_move_assignable_v<FieldPageState>);
    m_regionalFieldView = fields;
    // Preserve legacy observer ordering. Regional water settles after foliage and events.
    if (!RegionalWaterEnabled()) {
        SettleWaterAuthority(defer_water_authority);
    }
    if (m_regionFault) {
        throw std::runtime_error("Water authority settlement refused");
    }
    auto* foliage = m_foliageStep && m_foliageStep->active ? m_foliageStep.get() : nullptr;
    if (foliage && m_activeRegionLedger.next_persistent_id() != foliage->registry.initial_id()) {
        throw std::runtime_error("Stale foliage allocator");
    }
    const auto ages = energy ? energy->transaction.ages()
                             : std::span<const std::pair<RegionKey, std::uint64_t>>{};
    const auto next_id =
        foliage ? foliage->registry.next_id() : m_activeRegionLedger.next_persistent_id();
    if (foliage) {
        std::vector<RegionKey> resumed;
        resumed.reserve(foliage->windows.resumes.size());
        for (const auto& [key, token] : foliage->windows.resumes) {
            const auto found = m_activeRegionLedger.records().find(key);
            if (found == m_activeRegionLedger.records().end() ||
                found->second.state == RegionState::Frozen || token == 0 ||
                found->second.frozen_at != token) {
                throw std::runtime_error("Stale foliage resume token");
            }
            resumed.push_back(key);
        }
        // Stage the exclusive completion stamps of the windows this commit materializes.
        // Capacity failure throws here, before any publication, into the region fault path.
        m_activeRegionLedger.prepare_foliage_completions(resumed, m_worldClock);
    }
    // Validate all known work before publishing foliage or energy. A consumer may have
    // invalidated an owner; final admission also rechecks callbacks and regional water.
    if (!m_activeRegionLedger.prepare_energy_work(ages, m_regionCompletedWork, next_id)) {
        throw std::runtime_error("Regional registers refused");
    }
    if (foliage) {
        foliage->PreparePublication(*this);
    } else if (m_foliageStep && !m_foliageStep->blocked) {
        m_foliageStep->PrepareIdlePublication(*this);
    }
    // Backend bindings and weather projections can allocate. Prepare them against
    // the candidate before publishing any regional registers or foliage payloads.
    const bool regional =
        m_activeRegionsEnabled && (m_fieldPages.has_ambient() || (fields && fields->has_ambient()));
    if (regional != m_regionalFieldsBound) {
        BindRegionalFieldQueries();
        ProjectRegionalWeather(m_worldClock.tick(), false);
    }
    // Callbacks need ages and IDs now, but work remains private until ambient commit.
    // The full preparation above already reserved the bounded publication scratch.
    if (!m_activeRegionLedger.prepare_energy_work(ages, {}, next_id)) {
        throw std::runtime_error("Regional registers refused");
    }
    m_activeRegionLedger.commit_energy_work();
    if (energy) {
        energy->transaction.commit();
    }
    if (fields) {
        m_fieldPages.adopt_scent_state(*fields);
        if (fields->scent_capture_visits() != 0) {
            fields->reuse_scent_buffers(m_scentChangeBuffers);
        }
    }
    if (std::exchange(m_scentRecenterPending, false)) {
        // Event callbacks can move the spawn after capture; project the committed candidate.
        RestoreRegionalScent();
    }
}

void GameSession::PublishRegionCompletedWork(RegionalEnergyStep* energy,
                                             bool defer_water_authority) {
    if (!m_activeRegionsEnabled) {
        return;
    }
    // Consumers already published scent, foliage, energy ages and foliage IDs before callbacks.
    // Publish the combined totals exactly once, including this tick's water.
    if (RegionalWaterEnabled()) {
        SettleWaterAuthority(defer_water_authority);
    }
    if (m_regionFault) {
        throw std::runtime_error("Water authority settlement refused");
    }
    // Reuse only participating ages, preserving the sparse publication diagnostic
    // across the final work pass. These ages were already admitted before callbacks.
    const auto ages = energy ? energy->transaction.ages()
                             : std::span<const std::pair<RegionKey, std::uint64_t>>{};
    if (!m_activeRegionLedger.prepare_energy_work(ages, m_regionCompletedWork)) {
        throw std::runtime_error("Regional registers refused");
    }
    m_activeRegionLedger.commit_energy_work();
    m_regionCompletedWork.clear();
}

FieldPageView GameSession::RegionalFields() const {
    return {m_fieldPages, m_regionalFieldView};
}

std::uint16_t GameSession::SampleRegionalChannel(int channel, const Vec3& position) const {
    if (!std::isfinite(position.x) || !std::isfinite(position.z) || position.x < -16777216.0f ||
        position.x >= 16777216.0f || position.z < -16777216.0f || position.z >= 16777216.0f)
        return 0;
    const auto x = static_cast<std::int32_t>(std::floor(static_cast<double>(position.x) / 24.0));
    const auto z = static_cast<std::int32_t>(std::floor(static_cast<double>(position.z) / 24.0));
    std::uint16_t value = 0;
    if (RegionalFields().sample(channel, x, z, value))
        return value;
    const auto seed = static_cast<std::uint64_t>(m_numericSeed);
    return FieldPageState::seed_value(
        seed, channel, x, z, m_worldClock.tick() / FieldPageState::kCadenceTicks);
}

std::string GameSession::RegionalAmbientHash(std::uint8_t channels, bool weather) const {
    auto bytes = RegionalFields().ambient_bytes(channels, weather);
    // Anchor diagnostics belong to the ambient slots, not the per-owner freeze digest.
    bytes += "|ambient_anchor:";
    for (const float coordinate : {m_ambientFieldAnchor.x, m_ambientFieldAnchor.z}) {
        const auto bits = std::bit_cast<std::uint32_t>(coordinate);
        for (int i = 0; i < 4; ++i)
            bytes.push_back(static_cast<char>((bits >> (8 * i)) & 255));
    }
    return Persistence::StableChecksum(bytes);
}

std::string GameSession::ComputeRegionalWindSubHash() const {
    return RegionalAmbientHash(3, false);
}

std::string GameSession::ComputeRegionalWeatherSubHash() const {
    return RegionalAmbientHash(12, true);
}

std::string GameSession::ComputeRegionalAetherSubHash() const {
    return RegionalAmbientHash(16, false);
}

bool GameSession::CanSampleRegionalWindInParallel() const noexcept {
    // Water finishes before field publication. Both page stores, the seed and
    // the clock stay fixed, and missing channels use pure seed arithmetic.
    return true;
}

bool GameSession::CanSampleRegionalWeatherInParallel() const noexcept {
    // Weather reads the same tick view, then calls the current wind binding.
    return !m_windFieldSystem || m_windFieldSystem->CanSampleWindInParallel();
}

Vec2 GameSession::SampleRegionalWind(const Vec3& position, Systems::WindLayer layer) const {
    // Stored signed words are 1/1024 m/s. Higher layers use exact powers of two.
    const float scale = layer == Systems::WindLayer::Ground ? 1.0f
                        : layer == Systems::WindLayer::Mid  ? 2.0f
                                                            : 4.0f;
    return Vec2(
        static_cast<float>(std::bit_cast<std::int16_t>(SampleRegionalChannel(0, position))) *
            (scale / 1024.0f),
        static_cast<float>(std::bit_cast<std::int16_t>(SampleRegionalChannel(1, position))) *
            (scale / 1024.0f));
}

Systems::WeatherSample GameSession::SampleRegionalWeather(const Vec3& position) const {
    Systems::WeatherSample sample;
    const auto moisture = SampleRegionalChannel(2, position);
    const auto front = SampleRegionalChannel(3, position);
    const auto phase = m_worldClock.spring_phase(m_worldClock.tick());
    const bool cold_season = phase >= 0.5625 && phase < 0.9375;
    sample.category = front < 13107   ? Systems::WeatherCategory::Clear
                      : front < 26214 ? Systems::WeatherCategory::Overcast
                      : front < 39321 ? Systems::WeatherCategory::Rain
                      : front < 52428 ? (cold_season ? Systems::WeatherCategory::Snow
                                                     : Systems::WeatherCategory::Rain)
                                      : Systems::WeatherCategory::Fog;
    sample.precip_intensity = sample.category == Systems::WeatherCategory::Rain ||
                                      sample.category == Systems::WeatherCategory::Snow
                                  ? static_cast<float>(moisture) / 65535.0f
                                  : 0.0f;
    sample.wind = m_windFieldSystem ? m_windFieldSystem->SampleWind(position) : Vec2(0.0f);
    return sample;
}

float GameSession::SampleRegionalAether(const Vec3& position) const {
    return static_cast<float>(SampleRegionalChannel(4, position)) / 65535.0f;
}

void GameSession::BindRegionalFieldQueries() {
    if (!m_windFieldSystem || !m_weatherSystem || !m_aetherFieldSystem)
        return;
    const bool regional =
        m_activeRegionsEnabled &&
        (m_fieldPages.has_ambient() || (m_regionalFieldView && m_regionalFieldView->has_ambient()));
    if (!regional) {
        m_regionalWeatherBoundaryOwners.clear();
        m_regionalWeatherBoundaryShifts.clear();
        m_regionalAmbientOwners.clear();
        m_windFieldSystem->BindRegionalBackend({}, {});
        m_weatherSystem->BindRegionalBackend({}, {});
        m_aetherFieldSystem->BindRegionalBackend({}, {});
        m_regionalFieldsBound = false;
        return;
    }
    m_regionalFieldsBound = true;
    m_windFieldSystem->BindRegionalSession(*this);
    m_weatherSystem->BindRegionalSession(*this);
    m_aetherFieldSystem->BindRegionalSession(*this);
}

namespace {

Systems::StormCell ProjectStorm(const RegionalStorm& storm) {
    return {Vec2(std::bit_cast<float>(storm.center_x), std::bit_cast<float>(storm.center_z)),
            Vec2(std::bit_cast<float>(storm.velocity_x), std::bit_cast<float>(storm.velocity_z)),
            std::bit_cast<float>(storm.intensity),
            storm.spawn_tick,
            storm.lifetime_ticks,
            storm.seed_salt};
}

bool SameStormProjection(const RegionalStorm& a, const RegionalStorm& b) {
    return a.center_x == b.center_x && a.center_z == b.center_z && a.velocity_x == b.velocity_x &&
           a.velocity_z == b.velocity_z && a.intensity == b.intensity &&
           a.spawn_tick == b.spawn_tick && a.lifetime_ticks == b.lifetime_ticks &&
           a.seed_salt == b.seed_salt;
}

Systems::StrikeEvent ProjectStrike(const RegionalStrike& strike) {
    return {strike.strike_tick,
            std::bit_cast<float>(strike.world_x),
            std::bit_cast<float>(strike.world_z),
            std::bit_cast<float>(strike.magnitude),
            strike.storm_salt};
}

} // namespace

void GameSession::UpdateRegionalWeatherBoundaryOwner(RegionKey owner,
                                                     const FieldPageState& fields) {
    if (const auto previous = m_regionalWeatherBoundaryShifts.find(owner);
        previous != m_regionalWeatherBoundaryShifts.end()) {
        const auto bucket = m_regionalWeatherBoundaryOwners.find(previous->second);
        if (bucket != m_regionalWeatherBoundaryOwners.end()) {
            bucket->second.erase(owner);
            if (bucket->second.empty()) {
                m_regionalWeatherBoundaryOwners.erase(bucket);
            }
        }
        m_regionalWeatherBoundaryShifts.erase(previous);
    }
    const auto& records = m_activeRegionLedger.records();
    const auto source = records.find(owner);
    for (auto bucket = m_regionalAmbientOwners.begin(); bucket != m_regionalAmbientOwners.end();) {
        bucket->second.erase(owner);
        if (bucket->second.empty()) {
            bucket = m_regionalAmbientOwners.erase(bucket);
        } else {
            ++bucket;
        }
    }
    if (source == records.end() || source->second.state == RegionState::Frozen) {
        return;
    }
    if (fields.owned_initialized_cells(owner) != 0) {
        m_regionalAmbientOwners[source->second.cadence_shift].insert(owner);
    }
    const auto* weather = fields.owner_weather(owner);
    if (!weather) {
        return;
    }
    std::optional<std::uint8_t> first_shift;
    for (const auto& storm : weather->storms) {
        ++m_regionalWeatherScanCount;
        const float x = std::bit_cast<float>(storm.center_x) +
                        std::bit_cast<float>(storm.velocity_x) * (1.0f / 30.0f);
        const float z = std::bit_cast<float>(storm.center_z) +
                        std::bit_cast<float>(storm.velocity_z) * (1.0f / 30.0f);
        if (!std::isfinite(x) || !std::isfinite(z) || x < -16777216.0f || x >= 16777216.0f ||
            z < -16777216.0f || z >= 16777216.0f) {
            continue;
        }
        const RegionKey target{
            static_cast<std::int32_t>(std::floor(static_cast<double>(x) / 512.0)),
            static_cast<std::int32_t>(std::floor(static_cast<double>(z) / 512.0))};
        if (target == owner) {
            continue;
        }
        auto shift = source->second.cadence_shift;
        bool eligible = true;
        // Cardinal witnesses also gate a diagonal handover.
        for (const auto witness :
             {target, RegionKey{target.x, owner.z}, RegionKey{owner.x, target.z}}) {
            const auto record = records.find(witness);
            if (record == records.end() || record->second.state == RegionState::Frozen) {
                eligible = false;
                break;
            }
            shift = std::max(shift, record->second.cadence_shift);
        }
        if (eligible && (!first_shift || shift < *first_shift)) {
            first_shift = shift;
        }
    }
    if (first_shift) {
        m_regionalWeatherBoundaryOwners[*first_shift].insert(owner);
        m_regionalWeatherBoundaryShifts.emplace(owner, *first_shift);
    }
}

void GameSession::ProjectRegionalWeather(std::uint64_t tick,
                                         bool restoring,
                                         const std::map<RegionKey, std::uint64_t>* work) {
    if (!m_regionalFieldsBound || !m_weatherSystem) {
        return;
    }
    if (work && m_regionalFieldView) {
        m_weatherSystem->RevealRegionalStrikeSchedule();
        const auto& changed = m_regionalFieldView->weather_owners();
        // Ownership and active age are absent from the projection. Retain identities across
        // updates and handovers; remove only storms absent from the participating result.
        for (const auto& [owner, next] : changed) {
            const auto* previous = m_fieldPages.owner_weather(owner);
            if (!previous) {
                continue;
            }
            m_regionalWeatherProjectionVisitCount +=
                previous->storms.size() + previous->strikes.size();
            for (const auto& storm : previous->storms) {
                if (!m_regionalFieldView->has_storm_identity(storm.spawn_tick, storm.seed_salt)) {
                    m_weatherSystem->EraseRegionalStorm({storm.spawn_tick, storm.seed_salt});
                }
            }
            for (const auto& strike : previous->strikes) {
                if (std::find(next.strikes.begin(), next.strikes.end(), strike) ==
                    next.strikes.end()) {
                    m_weatherSystem->EraseRegionalStrike(ProjectStrike(strike));
                }
            }
        }
        for (const auto& [owner, next] : changed) {
            const auto* previous = m_fieldPages.owner_weather(owner);
            m_regionalWeatherProjectionVisitCount += next.storms.size() + next.strikes.size();
            for (const auto& storm : next.storms) {
                if (!previous || std::none_of(previous->storms.begin(),
                                              previous->storms.end(),
                                              [&](const auto& old) {
                                                  return SameStormProjection(old, storm);
                                              })) {
                    m_weatherSystem->PutRegionalStorm(ProjectStorm(storm));
                    ++m_regionalWeatherProjectionCount;
                }
            }
            for (const auto& strike : next.strikes) {
                if (!previous ||
                    std::find(previous->strikes.begin(), previous->strikes.end(), strike) ==
                        previous->strikes.end()) {
                    m_weatherSystem->PutRegionalStrike(ProjectStrike(strike));
                }
            }
        }
        m_weatherSystem->RefreshRegionalWeather(tick, m_ambientFieldAnchor);
        return;
    }
    // Bootstrap, restore and fault recovery may flatten all authority outside advancement.
    std::vector<Systems::StormCell> storms;
    std::vector<Systems::StrikeEvent> strikes;
    for (const auto& storm : RegionalFields().storms()) {
        storms.push_back(ProjectStorm(storm));
        ++m_regionalWeatherProjectionCount;
    }
    for (const auto& strike : RegionalFields().strikes()) {
        strikes.push_back(ProjectStrike(strike));
    }
    m_weatherSystem->AdoptRegionalWeather(
        tick, m_ambientFieldAnchor, std::move(storms), std::move(strikes), true, restoring);
    m_regionalWeatherBoundaryOwners.clear();
    m_regionalWeatherBoundaryShifts.clear();
    m_regionalAmbientOwners.clear();
    for (const auto& [owner, record] : m_activeRegionLedger.records()) {
        (void)record;
        UpdateRegionalWeatherBoundaryOwner(
            owner, m_regionalFieldView ? *m_regionalFieldView : m_fieldPages);
    }
}

void GameSession::StepRegionalWeather(FieldPageState* fields, std::uint64_t tick) {
    if (!m_regionalWeatherParticipating || !fields) {
        if (m_regionalFieldsBound && m_weatherSystem)
            m_weatherSystem->RefreshRegionalWeather(tick, m_ambientFieldAnchor);
        return;
    }
    if (!m_regionalFieldsBound) {
        // First activation binds all three samplers to the borrowed candidate before any
        // consumer advances. There is no live ambient authority to flatten or reindex here;
        // AdvanceRegionalWeather indexes only participating owners. Fault recovery unbinds
        // these queries and reconstructs presentation from the unchanged live authority.
        BindRegionalFieldQueries();
        if (m_weatherSystem)
            m_weatherSystem->AdoptRegionalWeather(tick, m_ambientFieldAnchor, {}, {}, true);
    }
    const auto work = AdvanceRegionalWeather(*fields, tick);
    if (m_weatherSystem) {
        m_weatherSystem->ResetRegionalProjectionWork();
    }
    ProjectRegionalWeather(tick, false, &work);
    if (m_weatherSystem) {
        m_regionalWeatherProjectionVisitCount += m_weatherSystem->RegionalProjectionWork();
    }
}

std::map<RegionKey, std::uint64_t> GameSession::AdvanceRegionalWeather(FieldPageState& fields,
                                                                       std::uint64_t tick) {
    // Include the initial due-owner filter in the observational cost oracle.
    m_regionalWeatherScheduleVisits += m_regionSchedule.due.size();
    // All mutations stay in the tick candidate until completed work is admitted.
    const auto& records = m_activeRegionLedger.records();
    const std::set<RegionKey> scheduled_due(m_regionSchedule.due.begin(),
                                            m_regionSchedule.due.end());
    auto due_list = m_regionSchedule.due;
    std::erase_if(due_list, [this, &fields](RegionKey owner) {
        return !m_fieldPages.owns_weather(owner) && fields.owned_initialized_cells(owner) == 0;
    });
    std::sort(due_list.begin(), due_list.end());
    const std::set<RegionKey> due(due_list.begin(), due_list.end());
    const auto eligible = [&records](RegionKey owner) {
        const auto found = records.find(owner);
        return found != records.end() && found->second.state != RegionState::Frozen;
    };
    const auto common = [&records, &eligible, tick](RegionKey source, RegionKey destination) {
        if (!eligible(source) || !eligible(destination))
            return false;
        const auto shift =
            std::max(records.at(source).cadence_shift, records.at(destination).cadence_shift);
        return shift < 63 && (tick & ((std::uint64_t{1} << shift) - 1)) == 0;
    };
    const auto owner_of = [](float x, float z) {
        return RegionKey{static_cast<std::int32_t>(std::floor(static_cast<double>(x) / 512.0)),
                         static_cast<std::int32_t>(std::floor(static_cast<double>(z) / 512.0))};
    };
    const auto mix = [](std::uint64_t value) {
        value += 0x9e3779b97f4a7c15ull;
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
        return value ^ (value >> 31);
    };
    const auto unit = [&mix](std::uint64_t key) {
        return static_cast<float>(mix(key) >> 40) / 16777216.0f;
    };
    const auto seed = static_cast<std::uint64_t>(m_numericSeed);
    std::map<RegionKey, std::uint64_t> work;
    auto clock_count = fields.weather_clock_count();
    for (const auto owner : due_list) {
        ++m_regionalWeatherScanCount;
        auto& weather = fields.stage_weather_owner(owner);
        const auto age = weather.clock.value_or(0);
        if (age + 1 >= WorldClock::kTickLimit ||
            (!weather.clock && clock_count == FieldPageState::kMaxWeatherClocks)) {
            throw std::overflow_error("Regional weather clock admission failed");
        }
        if (!weather.clock) {
            ++clock_count;
        }
        weather.clock = age + 1;
        ++work[owner];
    }
    // This index contains only non-frozen owners with stored outward displacement.
    // The source common phase can open independently of its interior phase.
    for (const auto& [shift, owners] : m_regionalWeatherBoundaryOwners) {
        if (shift >= 63 || (tick & ((std::uint64_t{1} << shift) - 1)) != 0) {
            continue;
        }
        for (const auto owner : owners) {
            ++m_regionalWeatherScanCount;
            if (HasDueWeatherBoundary(owner,
                                      m_fieldPages,
                                      records,
                                      scheduled_due,
                                      tick,
                                      m_regionalWeatherScanCount)) {
                fields.stage_weather_owner(owner);
            }
        }
    }
    std::vector<RegionalStorm> previous_storms;
    std::map<RegionKey, std::size_t> strike_counts, storm_counts;
    auto storm_total = fields.storm_count();
    auto strike_total = fields.strike_count();
    for (const auto& [owner, old_weather] : fields.weather_owners()) {
        (void)old_weather;
        auto& weather = fields.stage_weather_owner(owner);
        m_regionalWeatherScanCount += weather.storms.size();
        for (const auto& storm : weather.storms) {
            if (!due.contains(owner) || storm.active_age + 1 < storm.lifetime_ticks) {
                ++storm_counts[owner];
            } else {
                --storm_total;
            }
        }
        // Keep an explicit zero reservation for owners whose storms all expired.
        storm_counts.try_emplace(owner, 0);
        previous_storms.insert(previous_storms.end(), weather.storms.begin(), weather.storms.end());
        weather.storms.clear();
        if (due.contains(owner)) {
            m_regionalWeatherScanCount += weather.strikes.size();
            work[owner] += weather.strikes.size();
            strike_total -= weather.strikes.size();
            weather.strikes.clear();
        }
        strike_counts[owner] = weather.strikes.size();
    }
    const auto occupancy = [&fields](auto& counts, RegionKey owner, bool storm) -> std::size_t& {
        const auto found = counts.find(owner);
        if (found != counts.end()) {
            return found->second;
        }
        const auto* weather = fields.owner_weather(owner);
        const auto count = weather ? (storm ? weather->storms.size() : weather->strikes.size()) : 0;
        return counts.emplace(owner, count).first->second;
    };
    std::sort(previous_storms.begin(), previous_storms.end(), [](const auto& a, const auto& b) {
        return std::pair{a.spawn_tick, a.seed_salt} < std::pair{b.spawn_tick, b.seed_salt};
    });
    std::set<std::pair<std::uint64_t, std::uint32_t>> identities;
    for (auto storm : previous_storms) {
        ++m_regionalWeatherScanCount;
        const auto source = storm.owner;
        if (!eligible(source)) {
            identities.emplace(storm.spawn_tick, storm.seed_salt);
            fields.stage_weather_owner(source).storms.push_back(storm);
            continue;
        }
        const bool interior_due = due.contains(source);
        float x = std::bit_cast<float>(storm.center_x), z = std::bit_cast<float>(storm.center_z);
        float vx = std::bit_cast<float>(storm.velocity_x),
              vz = std::bit_cast<float>(storm.velocity_z);
        if (interior_due) {
            ++storm.active_age;
            ++work[source];
            if (storm.active_age >= storm.lifetime_ticks)
                continue;
            const auto wind =
                m_windFieldSystem->SampleWind(Vec3{x, 5, z}, Systems::WindLayer::Ground);
            // Persisted lifetime also defines the storm's propagation/envelope time scale.
            // Existing short-lived cells retain their continuation until they expire.
            const float time_scale =
                std::max(1.0f, static_cast<float>(storm.lifetime_ticks) / 240.0f);
            vx = wind.x / time_scale;
            vz = wind.y / time_scale;
            storm.velocity_x = std::bit_cast<std::uint32_t>(vx);
            storm.velocity_z = std::bit_cast<std::uint32_t>(vz);
            const auto remaining = storm.lifetime_ticks - storm.active_age;
            const float intensity = std::min(
                1.0f,
                static_cast<float>(std::min(storm.active_age, remaining)) / (45.0f * time_scale));
            storm.intensity = std::bit_cast<std::uint32_t>(intensity);
        }
        const auto dither_key =
            mix((seed + FieldPageState::kWeatherSeedOffset) ^ 0x4452494654303031ull ^
                (static_cast<std::uint64_t>(storm.seed_salt) << 32) ^
                (storm.spawn_tick * 0xc2b2ae3d27d4eb4full) ^
                (static_cast<std::uint64_t>(storm.active_age) * 0x165667b19e3779f9ull));
        float px = AdvanceStormAxis(x, vx, unit(dither_key ^ 0x243f6a8885a308d3ull)),
              pz = AdvanceStormAxis(z, vz, unit(dither_key ^ 0x13198a2e03707344ull));
        // Discard blocked displacement; no hidden accumulated motion. World limits are sealed.
        const bool valid_position = std::isfinite(px) && std::isfinite(pz) && px >= -16777216.0f &&
                                    px < 16777216.0f && pz >= -16777216.0f && pz < 16777216.0f;
        const auto destination = valid_position ? owner_of(px, pz) : source;
        bool transfer = valid_position && destination != source &&
                        scheduled_due.contains(destination) && common(source, destination);
        if (transfer && destination.x != source.x && destination.z != source.z)
            transfer = common(source, {destination.x, source.z}) &&
                       common(source, {source.x, destination.z});
        transfer = transfer &&
                   occupancy(storm_counts, destination, true) < FieldPageState::kMaxOwnerStorms;
        if (transfer) {
            --storm_counts[source];
            ++storm_counts[destination];
            storm.owner = destination;
            ++work[source];
            ++work[destination];
        } else if (interior_due) {
            const float low_x = static_cast<float>(source.x) * 512.0f;
            const float low_z = static_cast<float>(source.z) * 512.0f;
            px = valid_position ? std::clamp(px, low_x, std::nextafter(low_x + 512.0f, low_x)) : x;
            pz = valid_position ? std::clamp(pz, low_z, std::nextafter(low_z + 512.0f, low_z)) : z;
        } else {
            px = x;
            pz = z;
        }
        storm.center_x = std::bit_cast<std::uint32_t>(px);
        storm.center_z = std::bit_cast<std::uint32_t>(pz);
        // Strike cadence uses active age and scales with the storm's time scale,
        // like velocity and the intensity envelope.
        const auto strike_interval = FieldPageState::storm_strike_interval(storm.lifetime_ticks);
        const float intensity = std::bit_cast<float>(storm.intensity);
        if (interior_due && storm.active_age % strike_interval == 0 && intensity >= 0.45f) {
            auto key = mix((seed + FieldPageState::kWeatherSeedOffset) ^
                           FieldPageState::kWeatherStrikeDomain ^
                           (static_cast<std::uint64_t>(storm.seed_salt) * 0x9e3779b97f4a7c15ull));
            key = mix(key ^ ((storm.active_age / strike_interval) * 0xff51afd7ed558ccdull));
            if (unit(key) < 0.4f * intensity) {
                const float sx = px + (unit(key ^ 0x1111222233334444ull) * 2.0f - 1.0f) * 180.0f;
                const float sz = pz + (unit(key ^ 0x5555666677778888ull) * 2.0f - 1.0f) * 180.0f;
                if (std::isfinite(sx) && std::isfinite(sz) && sx >= -16777216.0f &&
                    sx < 16777216.0f && sz >= -16777216.0f && sz < 16777216.0f) {
                    const auto target = owner_of(sx, sz);
                    // A target already holding its strike maximum drops this strike
                    // deterministically.
                    if (eligible(target) &&
                        (target == storm.owner || common(storm.owner, target)) &&
                        occupancy(strike_counts, target, false) <
                            FieldPageState::kMaxOwnerStrikes &&
                        strike_total < FieldPageState::kMaxStrikes) {
                        const float magnitude = std::min(
                            1.0f, 0.55f * intensity + 0.45f * unit(key ^ 0x99990000aaaabbbbull));
                        fields.stage_weather_owner(target).strikes.push_back(
                            {target,
                             tick,
                             std::bit_cast<std::uint32_t>(sx),
                             std::bit_cast<std::uint32_t>(sz),
                             std::bit_cast<std::uint32_t>(magnitude),
                             storm.seed_salt,
                             0});
                        ++strike_counts[target];
                        ++strike_total;
                        ++work[storm.owner];
                        if (target != storm.owner)
                            ++work[target];
                    }
                }
            }
        }
        identities.emplace(storm.spawn_tick, storm.seed_salt);
        fields.stage_weather_owner(storm.owner).storms.push_back(storm);
    }
    for (const auto owner : due_list) {
        if (storm_counts[owner] >= FieldPageState::kMaxOwnerStorms ||
            storm_total >= FieldPageState::kMaxStorms)
            continue;
        const auto age = fields.stage_weather_owner(owner).clock.value_or(0);
        if (age % FieldPageState::kStormSpawnEpochTicks != 0)
            continue;
        auto key =
            mix((seed + FieldPageState::kWeatherSeedOffset) ^ FieldPageState::kWeatherSpawnDomain ^
                ((age / FieldPageState::kStormSpawnEpochTicks) * 0x100000001b3ull));
        key ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(owner.x)) * 0x9e3779b1u;
        key ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(owner.z)) * 0x85ebca77u;
        if (unit(key) >= 0.55f)
            continue;
        const float x = static_cast<float>(owner.x) * 512.0f + 256.0f +
                        (unit(key ^ 0xaaaa5555ull) * 2.0f - 1.0f) * 204.8f;
        const float z = static_cast<float>(owner.z) * 512.0f + 256.0f +
                        (unit(key ^ 0x5555aaaaull) * 2.0f - 1.0f) * 204.8f;
        const auto wind = m_windFieldSystem->SampleWind(Vec3{x, 5, z}, Systems::WindLayer::Ground);
        const auto salt = static_cast<std::uint32_t>(mix(key ^ 0xc0ffeeull));
        if (fields.has_storm_identity(tick, salt) || !identities.emplace(tick, salt).second) {
            continue;
        }
        fields.stage_weather_owner(owner).storms.push_back(
            {owner,
             std::bit_cast<std::uint32_t>(x),
             std::bit_cast<std::uint32_t>(z),
             std::bit_cast<std::uint32_t>(wind.x / FieldPageState::kStormTimeScale),
             std::bit_cast<std::uint32_t>(wind.y / FieldPageState::kStormTimeScale),
             0,
             tick,
             FieldPageState::kStormLifetimeTicks,
             salt,
             0});
        ++storm_counts[owner];
        ++storm_total;
        ++work[owner];
    }
    if (!fields.prepare_weather_update()) {
        throw std::runtime_error("Regional weather state admission failed");
    }
    m_regionalWeatherScanCount += fields.weather_validation_visits();
    for (const auto& [owner, weather] : fields.weather_owners()) {
        (void)weather;
        UpdateRegionalWeatherBoundaryOwner(owner, fields);
    }
    for (const auto& [owner, updates] : work)
        m_regionCompletedWork.push_back({owner, 0, 0, 0, updates});
    return work;
}

void GameSession::SetRegionSchedulerConfig(RegionSchedulerConfig config) {
    if (m_worldSystem)
        throw std::logic_error("Set region scheduler configuration before creating a world");
    ReplaceActiveRegionLedger(ActiveRegionLedger(config));
    m_groundObjects.clear();
    m_fieldPages.clear();
    m_traceField.clear();
    m_exploredAreas.clear();
    m_discoveredPlaces.clear();
    m_placeSearch.clear();
    ClearTraceObserverState();
    m_scentCandidate.reset();
    m_regionSchedulerOverride = config;
}
void GameSession::ReplaceActiveRegionLedger(ActiveRegionLedger ledger) {
    m_activeRegionLedger = std::move(ledger);
    m_creatureOwners.clear();
    m_pendingLocalSimulationAnchor.reset();
    // Retain the effective settings when create/transient/reset clears region state.
    m_regionSchedulerConfig = m_activeRegionLedger.config();
}
void GameSession::SettleWaterAuthority(bool deferred) {
    if (m_worldSystem && !deferred)
        m_worldSystem->sync_water_authority();
}

void GameSession::LatchRegionFault(std::uint64_t tick, std::string_view message) noexcept {
    m_regionalFieldView = nullptr;
    if (m_regionFault)
        return; // first fault wins
    // Even the fault text may be too large to allocate. Close tick admission first.
    m_regionFault.emplace();
    m_regionFault->tick = tick;
    m_simulationClock.reset(tick);
    if (m_foliageStep) {
        // Begin and admission can refuse before the candidate becomes active,
        // including preflight before the per-tick guard exists.
        if (m_foliageStep->published_tick != m_worldClock.tick()) {
            m_foliageStep->incomplete = !m_foliageStep->RestoreUnpublishedTicks(*this);
        }
        if (m_foliageStep->incomplete || m_foliageStep->prepared || m_foliageStep->active) {
            m_foliageStep->blocked = true;
        }
        m_foliageStep->registry.Abort();
        m_foliageStep->active = false;
        m_foliageStep->prepared = false;
        m_foliageStep->replay.reset();
        m_foliageStep->UpdateFarmingGate(*this);
    }
    m_activeRegionLedger.acknowledge_world_clock(m_worldClock);
    m_activeRegionLedger.clear_completed_work();
    m_regionCompletedWork.clear();
    m_regionWork.clear();
    try {
        RestoreAmbientFieldsAtTick(tick);
    } catch (...) {
        m_worldUsable = false;
    }
    try {
        m_regionFault->message.assign(message);
        LUMINUMBRA_CORE_ERROR("Region scheduler fault at tick {}: {}", tick, message);
    } catch (...) {
        // Diagnostics are best effort, including when the allocator remains unavailable.
    }
}
void GameSession::RecordExploredAreas(std::span<const Vec3> players) {
    for (const Vec3& player : players)
        m_exploredAreas.visit(player, Persistence::WorldSaveService::kTerrainGenerationRevision);
    if (!m_worldSystem)
        return;
    for (const Vec3& player : players) {
        if (!m_placeSearch.enter(player))
            continue;
        for (DiscoveredPlace& place : PlacesReached(*m_worldSystem, player)) {
            place.tick = GetSimulationTickCount();
            m_discoveredPlaces.add(std::move(place));
        }
    }
}
void GameSession::SetLocalPlayerSimulationPosition(const Vec3& feet, bool walking) {
    // Flying players and worlds without regions explore land too.
    RecordExploredAreas({&feet, 1});
    if (!m_activeRegionsEnabled || !walking) {
        return;
    }
    if (!ActiveRegionLedger::valid_anchor(feet)) {
        ++m_regionInputRejections.anchors;
        return;
    }
    if (SimulationHostIntegrationEnabled()) {
        m_pendingLocalSimulationAnchor = feet;
    } else {
        m_activeRegionLedger.set_local_anchor(feet);
    }
}
void GameSession::SetReplicatedSimulationAnchors(std::vector<Vec3> anchors) {
    RecordExploredAreas(anchors);
    if (m_activeRegionsEnabled)
        m_replicatedSimulationAnchors = std::move(anchors);
}
std::span<const Vec3> GameSession::SimulationAnchors() const {
    if (SimulationHostIntegrationEnabled() && !m_replicatedSimulationAnchors &&
        m_pendingLocalSimulationAnchor) {
        return {&*m_pendingLocalSimulationAnchor, 1};
    }
    return RegionalWaterAnchors(m_replicatedSimulationAnchors, m_activeRegionLedger.local_anchor());
}
bool GameSession::SetHostSimulationAnchors(std::span<const Vec3> anchors) {
    if (!SimulationHostIntegrationEnabled()) {
        return true;
    }
    // R2 admits at most 64 total owners. Retain capacity across host ticks;
    // explicit empty input stays distinct from the local-player fallback.
    if (anchors.size() > Systems::PhysicsSystem::kSimulationOwnerBudget ||
        !std::all_of(anchors.begin(), anchors.end(), ActiveRegionLedger::valid_anchor)) {
        return false;
    }
    RecordExploredAreas(anchors);
    if (!m_replicatedSimulationAnchors) {
        std::vector<Vec3> prepared;
        prepared.reserve(Systems::PhysicsSystem::kSimulationOwnerBudget);
        m_replicatedSimulationAnchors.emplace(std::move(prepared));
    } else {
        m_replicatedSimulationAnchors->reserve(Systems::PhysicsSystem::kSimulationOwnerBudget);
    }
    m_replicatedSimulationAnchors->assign(anchors.begin(), anchors.end());
    return true;
}
void GameSession::StepHostPhysics() {
    if (SimulationHostIntegrationEnabled() && m_physicsSystem) {
        // Host rigid bodies use the same fixed boundary as regional consumers.
        // Creature avatars are stepped by their admitted consumer below.
        const auto fixed_dt = static_cast<float>(m_simulationClock.fixed_dt());
        m_physicsSystem->update(fixed_dt);
        ++m_bodyTrace.rigid_updates;
        const auto physics_creatures = m_registry.view<Components::CreaturePhysicsComponent,
                                                       Components::CreatureComponent,
                                                       Components::TransformComponent>(
            entt::exclude<Components::CreatureRegionComponent>);
        if (physics_creatures.begin() == physics_creatures.end()) {
            m_physicsSystem->update_avatars(fixed_dt);
            ++m_bodyTrace.avatar_updates;
        }
    }
}
bool GameSession::PrepareSimulationCollisions(std::uint64_t tick) {
    // The roster's collision view is reserved here, before either host spends work;
    // a refusal leaves the tick unconsumed exactly like a refused legacy barrier.
    const bool frame =
        SimulationHostIntegrationEnabled() && tick == std::numeric_limits<std::uint64_t>::max();
    if (m_regionFault || (!frame && !PreparePlantCollisions()))
        return false;
    return PrepareLegacySimulationCollisions(tick) && PrepareBodyRosterView(tick);
}
bool GameSession::PrepareLegacySimulationCollisions(std::uint64_t tick) {
    if (!m_activeRegionsEnabled) {
        return true;
    }
    if (SimulationHostIntegrationEnabled() && m_regionFault) {
        return false;
    }
    if (!m_physicsSystem) {
        return true;
    }
    const auto anchors =
        SimulationHostIntegrationEnabled() ? SimulationAnchors() : std::span<const Vec3>{};
    // The scheduler and water selector reject malformed replicated anchors
    // individually. Collision admission must use the same valid subset. Fixed
    // storage and a checked input cap bound this pass to 64 owners.
    std::array<Vec3, Systems::PhysicsSystem::kSimulationOwnerBudget> valid{};
    if (anchors.size() > valid.size()) {
        return false;
    }
    std::size_t count = 0;
    for (const auto& anchor : anchors) {
        if (ActiveRegionLedger::valid_anchor(anchor)) {
            valid[count++] = anchor;
        }
    }
    return m_physicsSystem->prepare_simulation_collisions(
        {valid.data(), count}, tick, CreatureCollisionCandidates());
}
struct GameSession::BodyViewSession {
    body::CollisionLease lease{};
    body::MediumView medium{};
    std::vector<body::OwnerRequest> owners;
    std::vector<body::BodyKey> eligible;
};

namespace {
// The session's own grid-backed provider. Absent means the provider answered
// from its datum with no local simulation; a refused read is Unavailable, never
// a dry column.
class SessionMediumProvider final : public body::MediumProvider {
public:
    SessionMediumProvider(const GameSession& session,
                          Systems::WaterSystem* water,
                          const Systems::WindFieldSystem* wind)
        : m_session(session)
        , m_water(water)
        , m_wind(wind) {}

    [[nodiscard]] body::WaterSample Water(const glm::vec3& position) const override {
        body::WaterSample sample;
        if (!m_water) {
            return sample;
        }
        try {
            const float level = m_water->get_water_level_at(position.x, position.z);
            const Vec2 flow = m_water->get_water_flow_at(position.x, position.z);
            if (!std::isfinite(level) || !std::isfinite(flow.x) || !std::isfinite(flow.y)) {
                return sample;
            }
            sample.level = level;
            sample.flow = {flow.x, flow.y};
            sample.status = level == SEA_LEVEL && flow.x == 0.0f && flow.y == 0.0f
                                ? body::FieldStatus::Absent
                                : body::FieldStatus::Present;
        } catch (const std::exception&) {
            sample = {};
        }
        return sample;
    }

    [[nodiscard]] body::WindSample Wind(const glm::vec3& position) const override {
        body::WindSample sample;
        try {
            Vec2 wind{};
            if (m_session.ActiveRegionsEnabled()) {
                wind = m_session.SampleRegionalWind(position, Systems::WindLayer::Ground);
            } else if (m_wind) {
                wind = m_wind->SampleWind(position, Systems::WindLayer::Ground);
            } else {
                return sample;
            }
            if (std::isfinite(wind.x) && std::isfinite(wind.y)) {
                sample.wind = {wind.x, wind.y};
                sample.status = body::FieldStatus::Present;
            }
        } catch (const std::exception&) {
            sample = {};
        }
        return sample;
    }

private:
    const GameSession& m_session;
    Systems::WaterSystem* m_water;
    const Systems::WindFieldSystem* m_wind;
};
} // namespace

body::PrepareOutcome GameSession::ReserveBodyView(std::uint64_t tick,
                                                  std::span<const body::OwnerRequest> owners,
                                                  std::span<const body::OwnerGroupSpan> groups) {
    if (!m_bodyView) {
        m_bodyView = std::make_unique<BodyViewSession>();
    }
    m_bodyView->medium.valid = false;
    m_bodyView->lease = {};
    if (!m_physicsSystem || !m_worldSystem) {
        return {body::Refusal::MissingProvider, {}};
    }
    if (SimulationHostIntegrationEnabled() && m_regionFault) {
        return {body::Refusal::NoCollisionContract, {}};
    }
    // Owners first, then the host anchors that no owner already covers. Fixed
    // storage bounds the request to 64 entries; one more is refused by physics.
    std::array<body::OwnerRequest, body::kViewOwnerBudget + 1> request{};
    if (owners.size() > body::kViewOwnerBudget) {
        return m_physicsSystem->prepare_collision_view(owners, groups, tick);
    }
    std::size_t count = 0;
    for (const auto& owner : owners) {
        request[count++] = owner;
    }
    if (SimulationHostIntegrationEnabled()) {
        std::uint64_t index = 0;
        for (const auto& anchor : SimulationAnchors()) {
            const auto token = body::kHostAnchorTokenBit | index++;
            if (!ActiveRegionLedger::valid_anchor(anchor)) {
                continue;
            }
            const auto same = [&anchor](const body::OwnerRequest& other) {
                return std::bit_cast<std::array<std::uint32_t, 3>>(other.anchor) ==
                       std::bit_cast<std::array<std::uint32_t, 3>>(anchor);
            };
            if (std::any_of(
                    request.begin(), request.begin() + static_cast<std::ptrdiff_t>(count), same)) {
                continue;
            }
            if (count == request.size()) {
                break;
            }
            request[count++] = {token, anchor};
        }
    }
    const auto outcome = m_physicsSystem->prepare_collision_view(
        std::span<const body::OwnerRequest>(request.data(), count), groups, tick);
    m_bodyView->lease = outcome.lease;
    return outcome;
}

body::Refusal GameSession::FreezeBodyView(const body::MediumProvider* provider) {
    if (!m_bodyView || !m_physicsSystem) {
        return body::Refusal::Stale;
    }
    auto& session = *m_bodyView;
    const auto lease = session.lease;
    if (!m_physicsSystem->collision_lease_valid(lease)) {
        session.medium.valid = false;
        return body::Refusal::Stale;
    }
    const auto refusal = m_physicsSystem->freeze_collision_view(lease);
    if (refusal != body::Refusal::None) {
        return refusal;
    }
    if (session.medium.valid && session.medium.generation == lease.generation) {
        return body::Refusal::None; // sampled once per generation
    }
    const auto* view = m_physicsSystem->collision_view(lease);
    const SessionMediumProvider fallback(*this, m_waterSystem.get(), m_windFieldSystem.get());
    const body::MediumProvider& source = provider ? *provider : fallback;
    auto& medium = session.medium;
    medium = {};
    medium.generation = lease.generation;
    medium.tick = lease.tick;
    medium.edit_revision = lease.edit_revision;
    medium.count = view->owner_count;
    for (std::size_t i = 0; i < view->owner_count; ++i) {
        // Only the owner anchors the view covered buy a sample; a waiting owner
        // has no local coverage and so no field answer to freeze.
        auto& sample = medium.samples[i];
        sample.token = view->owners[i].token;
        sample.position = view->owners[i].anchor;
        if (view->owners[i].state != body::OwnerState::Covered) {
            continue;
        }
        sample.water = source.Water(sample.position);
        sample.wind = source.Wind(sample.position);
        medium.samples_taken += 2;
        medium.unavailable += (sample.water.status == body::FieldStatus::Unavailable ? 1u : 0u) +
                              (sample.wind.status == body::FieldStatus::Unavailable ? 1u : 0u);
    }
    medium.content_hash = body::HashMedium(medium);
    medium.valid = true;
    return body::Refusal::None;
}

const body::PreparedCollisionView* GameSession::BodyCollisionView() const {
    return m_bodyView && m_physicsSystem ? m_physicsSystem->collision_view(m_bodyView->lease)
                                         : nullptr;
}

const body::MediumView* GameSession::BodyMediumView() const {
    if (!m_bodyView || !m_physicsSystem || !m_bodyView->medium.valid ||
        !m_physicsSystem->collision_lease_valid(m_bodyView->lease) ||
        m_bodyView->medium.generation != m_bodyView->lease.generation) {
        return nullptr;
    }
    return &m_bodyView->medium;
}

namespace {

Vec3 MillimetresToMetres(const std::array<std::int64_t, 3>& mm) {
    return Vec3(static_cast<float>(static_cast<double>(mm[0]) / 1000.0),
                static_cast<float>(static_cast<double>(mm[1]) / 1000.0),
                static_cast<float>(static_cast<double>(mm[2]) / 1000.0));
}

constexpr std::int64_t kBodyGatherMarginMm = 250;

} // namespace

const GameSession::BodyParticipant*
GameSession::FindBodyParticipant(const body::BodyKey& key) const {
    for (const BodyParticipant& participant : m_bodyParticipants) {
        if (participant.key == key) {
            return &participant;
        }
    }
    return nullptr;
}

bool GameSession::AddBodyParticipant(body::BodyEntry entry,
                                     entt::entity entity,
                                     body::BodyLoad load) {
    namespace Comp = Luminumbra::Components;
    if (!m_physicsSystem) {
        return false;
    }
    const body::BodyState& state = entry.ledger.state();
    const body::BodyKey key = state.key;
    std::uint32_t slot = entry.host_slot;
    if (entity != entt::null) {
        if (!m_registry.valid(entity) || !m_registry.all_of<Comp::TransformComponent>(entity)) {
            return false;
        }
        // A regional creature controller retires its avatar slot whenever its region
        // freezes, so a body cannot hold that slot and only one of them may move it.
        const auto* controller = m_registry.try_get<Comp::CreatureControllerComponent>(entity);
        if ((controller && controller->physics_controlled) ||
            m_registry.all_of<luminumbra::ai::BodyWishSource>(entity)) {
            return false;
        }
        if (const auto* motor = m_registry.try_get<Comp::CreaturePhysicsComponent>(entity)) {
            slot = static_cast<std::uint32_t>(motor->avatar_index);
        }
    }
    if (slot != body::kNoHostSlot && slot >= m_physicsSystem->avatar_character_slot_count()) {
        return false;
    }
    for (const BodyParticipant& other : m_bodyParticipants) {
        if (other.key == key || (entity != entt::null && other.entity == entity) ||
            (slot != body::kNoHostSlot && other.slot == slot)) {
            return false;
        }
    }
    const Vec3 feet = MillimetresToMetres(state.position_mm);
    entry.host_slot = slot;
    if (!m_bodyRoster.Add(std::move(entry))) {
        return false;
    }
    m_bodyParticipants.push_back({key, entity, slot, load, {}});
    if (m_transientWorld && entity != entt::null &&
        m_registry.all_of<Comp::CreatureComponent>(entity)) {
        m_registry.emplace<luminumbra::ai::BodyWishSource>(entity, key);
    }
    if (slot != body::kNoHostSlot) {
        // Persistent: every legacy writer skips a frozen character, in every host mode.
        m_physicsSystem->set_avatar_frozen(slot, true, feet);
    }
    if (entity != entt::null &&
        m_registry.all_of<luminumbra::animation::AnimationPlayerComponent>(entity)) {
        m_registry.emplace_or_replace<luminumbra::animation::BodyOwnedPoseTag>(entity);
    }
    return true;
}

bool GameSession::SetBodyCondition(const body::BodyKey& key, const body::BodyCondition& condition) {
    const auto it = std::ranges::find(m_bodyParticipants, key, &BodyParticipant::key);
    if (it == m_bodyParticipants.end())
        return false;
    it->condition = condition;
    return true;
}

float GameSession::BodyWaterDepth(const body::BodyKey& key) const {
    const auto* participant = FindBodyParticipant(key);
    if (!participant || !participant->water_level)
        return 0.0f;
    const auto motion = BodyParticipantMotion(key);
    return motion ? std::max(0.0f, *participant->water_level - motion->position.y) : 0.0f;
}

bool GameSession::ComposeBiped(const body::BodyKey& key,
                               std::shared_ptr<const luminumbra::game::BipedPolicy> policy) {
    const auto it = std::ranges::find(m_bodyParticipants, key, &BodyParticipant::key);
    auto* entry = m_bodyRoster.Find(key);
    if (it == m_bodyParticipants.end() || !entry || it->biped || !policy || !policy->profile) {
        return false;
    }
    const auto& state = entry->ledger.state();
    body::BipedMemory motion;
    body::GroundMemory ground;
    if (!body::ReadBiped(*policy->profile, state, motion) ||
        !body::ReadGround(*policy->profile, state, ground)) {
        return false;
    }
    body::HandState hands;
    body::MeleeState melee;
    if (policy->arms && (!body::BodyHands::Read(*policy->profile, state, hands) ||
                         !body::ReadMelee(*policy->profile, state, melee))) {
        return false;
    }
    if (!m_bipeds) {
        m_bipeds = std::make_unique<luminumbra::game::BipedRoster>();
    }
    entry->ledger.BindSupport(policy->profile->verbs);
    it->biped = std::move(policy);
    return true;
}

bool GameSession::RemoveBodyParticipant(const body::BodyKey& key) {
    const auto it = std::find_if(m_bodyParticipants.begin(),
                                 m_bodyParticipants.end(),
                                 [&](const BodyParticipant& p) { return p.key == key; });
    if (it == m_bodyParticipants.end()) {
        return false;
    }
    const BodyParticipant participant = *it;
    const body::BodyEntry* entry = m_bodyRoster.Find(key);
    const Vec3 feet = entry ? MillimetresToMetres(entry->ledger.state().position_mm) : Vec3(0.0f);
    if (!DropHeldItems(key)) {
        return false;
    }
    std::erase_if(m_loggedIsolations,
                  [&](const LoggedIsolation& logged) { return logged.key == key; });
    m_bodyParticipants.erase(it);
    m_bodyRoster.Remove(key);
    ValidateBodyCommands(GetSimulationTickCount());
    if (participant.slot != body::kNoHostSlot && m_physicsSystem) {
        m_physicsSystem->set_avatar_frozen(participant.slot, false, feet);
    }
    if (participant.entity != entt::null && m_registry.valid(participant.entity)) {
        if (m_transientWorld)
            m_registry.remove<luminumbra::ai::BodyWishSource>(participant.entity);
        m_registry.remove<luminumbra::animation::BodyOwnedPoseTag>(participant.entity);
    }
    return true;
}

bool GameSession::QueueBodyImpulse(const body::BodyKey& key,
                                   const std::array<std::int32_t, 3>& delta_mm_s,
                                   std::uint64_t produced_tick) {
    body::BodyEntry* entry = m_bodyRoster.Find(key);
    if (entry == nullptr) {
        return false;
    }
    body::BodyImpulse impulse;
    impulse.tick = produced_tick;
    impulse.delta_mm_s = delta_mm_s;
    entry->pending.push_back(impulse);
    return true;
}

std::optional<GameSession::BodyMotionSample>
GameSession::BodyParticipantMotion(const body::BodyKey& key) const {
    const body::BodyEntry* entry = m_bodyRoster.Find(key);
    if (entry == nullptr) {
        return std::nullopt;
    }
    const body::BodyState& state = entry->ledger.state();
    BodyMotionSample sample;
    sample.position = MillimetresToMetres(state.position_mm);
    sample.velocity = Vec3(static_cast<float>(state.velocity_mm_s[0]) / 1000.0f,
                           static_cast<float>(state.velocity_mm_s[1]) / 1000.0f,
                           static_cast<float>(state.velocity_mm_s[2]) / 1000.0f);
    return sample;
}

bool GameSession::PrepareBodyRosterView(std::uint64_t tick) {
    m_bodyViewOwners.clear();
    if (m_bodyRoster.empty()) {
        return true;
    }
    const auto order = m_bodyRoster.SortedIndices();
    if (!m_bodyView)
        m_bodyView = std::make_unique<BodyViewSession>();
    auto& owners = m_bodyView->owners;
    owners.clear();
    owners.reserve(order.size());
    for (const std::size_t index : order) {
        const body::BodyState& state = m_bodyRoster.entries()[index].ledger.state();
        owners.push_back(
            {static_cast<body::OwnerToken>(owners.size()), MillimetresToMetres(state.position_mm)});
        m_bodyViewOwners.push_back(state.key);
    }
    if (!ReserveBodyView(tick, owners).ok()) {
        m_bodyViewOwners.clear();
        return false;
    }
    return true;
}

void GameSession::StepCreaturePhysicsAvatars(
    const luminumbra::ai::CreatureTickAdmission* admission) {
    if (!m_physicsSystem) {
        return;
    }
    if (StepCreatureAvatars(m_registry,
                            PlacedResidents(),
                            *m_physicsSystem,
                            admission,
                            m_bodyParticipants,
                            m_speciesTable.get(),
                            m_reproductionTuning.NaturalLifetimes(),
                            static_cast<float>(m_simulationClock.fixed_dt()))) {
        ++m_bodyTrace.creature_avatar_updates;
    }
}

void GameSession::SetBodyTickHooks(BodyTickHooks hooks) {
    m_bodyTickHooks = std::move(hooks);
}

bool GameSession::GatherBodyScene(const body::PathBox& box,
                                  body::CandidateSet& out,
                                  body::WorkBudget& budget,
                                  const std::optional<Vec3>& anchor) {
    out.count = 0;
    out.fault = body::SweepFault::UnknownGeometry;
    if (!m_physicsSystem) {
        return false;
    }
    body::GatherBox gather;
    gather.min = MillimetresToMetres(box.min_mm);
    gather.max = MillimetresToMetres(box.max_mm);
    if (m_bodyView && m_physicsSystem->collision_lease_valid(m_bodyView->lease) &&
        Systems::gather_sweep_candidates(
            *m_physicsSystem, m_bodyView->lease, gather, out, budget) == body::SweepFault::None) {
        return true;
    }
    if (!anchor) {
        return false;
    }
    // The top bit never belongs to a roster step, so this view cannot be reused as
    // one. Each probe has its own number, because one tick has one owner set.
    const std::uint64_t probe = (std::uint64_t{1} << 63) | ++m_bodyProbe;
    const body::OwnerRequest owner{0, *anchor};
    m_bodyViewOwners.clear();
    out.count = 0;
    out.fault = body::SweepFault::UnknownGeometry;
    return ReserveBodyView(probe, {&owner, 1}).ok() && FreezeBodyView() == body::Refusal::None &&
           Systems::gather_sweep_candidates(
               *m_physicsSystem, m_bodyView->lease, gather, out, budget) == body::SweepFault::None;
}

bool GameSession::AdmitBodySpawn(body::ContinuationPlan plan,
                                 Vec3 anchor,
                                 body::RestoredBodies& out,
                                 std::string& error) {
    if (!PreparePlantCollisions()) {
        error = "Plant collisions unavailable.";
        return false;
    }
    return AdmitBodySpawnAt(std::move(plan), anchor, false, out, error);
}

bool GameSession::AdmitBodySpawnAt(body::ContinuationPlan plan,
                                   Vec3 anchor,
                                   bool sampled,
                                   body::RestoredBodies& out,
                                   std::string& error) {
    const auto tick = GetSimulationTickCount();
    if (!plan.geometry.empty()) {
        return body::AdmitSpawn(plan, anchor, tick, out, error);
    }
    constexpr std::int64_t kSpawnMarginMm = 100;
    constexpr int kLiftStepMm = 100;
    constexpr int kLiftSteps = 20;
    body::BodyState stand;
    stand.yaw = plan.spawn_yaw;
    const Vec3 eye(0.0f, 1.8f * 0.95f, 0.0f);
    // A body never starts inside a rock. Every host moves it to the same clear ground.
    Vec3 feet = anchor - eye;
    if (const Vec3 clear = m_physicsSystem ? m_physicsSystem->feet_clear_of_rocks(feet) : feet;
        clear != feet) {
        feet = clear;
        anchor = clear + eye;
    }
    for (int axis = 0; axis < 3; ++axis) {
        if (!body::MetresToMm(feet[axis],
                              body::kAnchorLimitMm - 1,
                              stand.position_mm[static_cast<std::size_t>(axis)])) {
            error = "Invalid body spawn anchor.";
            return false;
        }
    }
    if (Residents::OverlapsBody(PlacedResidents(), stand, plan.standing)) {
        error = body::kBlockedClearance;
        return false;
    }
    auto box = body::PathBoxOf(stand, plan.standing, kSpawnMarginMm);
    box.max_mm[1] += kLiftSteps * kLiftStepMm;
    body::CandidateSet scene;
    body::WorkBudget work;
    const bool gathered =
        sampled ? SampleBodyScene(box, feet, scene, work) : GatherBodyScene(box, scene, work, feet);
    const auto* view = gathered ? BodyCollisionView() : nullptr;
    if (!view) {
        error = "The ground at the body spawn is not readable.";
        return false;
    }
    // Heavy props are published anew in every tick, so between ticks they can differ between
    // players. They make way for a body that stands in them.
    std::ranges::copy_if(
        scene.view(), std::back_inserter(plan.geometry), [](const auto& candidate) {
            const auto& id = candidate.target.geometry;
            return id.kind != body::GeometryKind::SolidFace || id.primary != body::kPropProvider;
        });
    plan.live_scene = true;
    for (int step = 0; step <= kLiftSteps; ++step) {
        const Vec3 lift(0.0f, static_cast<float>(step * kLiftStepMm) / 1000.0f, 0.0f);
        // Clearance tests nearby faces. Also reject an entire body buried below them.
        if (!body::OutsideTerrain(*view, feet + lift)) {
            error = body::kBlockedClearance;
            continue;
        }
        if (body::AdmitSpawn(plan, anchor + lift, tick, out, error)) {
            return true;
        }
        if (error != body::kBlockedClearance) {
            return false;
        }
    }
    return false;
}

bool GameSession::SampleBodyScene(const body::PathBox& box,
                                  const Vec3& anchor,
                                  body::CandidateSet& scene,
                                  body::WorkBudget& work) {
    if (!m_bodyView) {
        m_bodyView = std::make_unique<BodyViewSession>();
    }
    const body::OwnerRequest owner{0, anchor};
    const std::uint64_t probe = (std::uint64_t{1} << 63) | ++m_bodyProbe;
    body::GatherBox gather;
    gather.min = MillimetresToMetres(box.min_mm);
    gather.max = MillimetresToMetres(box.max_mm);
    m_bodyView->medium.valid = false;
    m_bodyView->lease = {};
    m_bodyViewOwners.clear();
    const auto sampled = m_physicsSystem
                             ? m_physicsSystem->sample_collision_view({&owner, 1}, probe)
                             : body::PrepareOutcome{body::Refusal::MissingProvider, {}};
    m_bodyView->lease = sampled.lease;
    return sampled.ok() && FreezeBodyView() == body::Refusal::None &&
           Systems::gather_sweep_candidates(
               *m_physicsSystem, m_bodyView->lease, gather, scene, work) == body::SweepFault::None;
}

bool GameSession::CheckRestoredBodies(std::string& error) {
    const auto& plan = m_continuationOptions.body_plan;
    if (!plan || !plan->host_checks_scene) {
        return true;
    }
    constexpr std::int64_t kCheckMarginMm = 100;
    for (const auto index : m_bodyRoster.SortedIndices()) {
        const auto& entry = m_bodyRoster.entries()[index];
        const auto& state = entry.ledger.state();
        const auto box = body::PathBoxOf(state, entry.shapes, kCheckMarginMm);
        const auto feet = MillimetresToMetres(state.position_mm);
        body::CandidateSet scene;
        body::WorkBudget work;
        const auto* view = SampleBodyScene(box, feet, scene, work) ? BodyCollisionView() : nullptr;
        if (!view) {
            error = "The ground at a saved body is not readable.";
            return false;
        }
        if (!body::OutsideTerrain(*view, feet)) {
            error = body::kBlockedClearance;
            return false;
        }
        if (!body::CheckBodyScene(*plan, m_bodyRoster, state.key, scene.view(), error)) {
            return false;
        }
        // The scene check already proved support. Residents can only obstruct a saved body.
        if (!PlacedResidents().empty()) {
            scene.count = 0;
            if (Residents::Gather(PlacedResidents(), box, scene, work) != body::SweepFault::None ||
                body::CheckClearance(entry, scene.view()) == body::BodyClearance::Blocked) {
                error = body::kBlockedClearance;
                return false;
            }
        }
    }
    return true;
}

// A refused step advances the same participants that were due and covered.
// Bipeds also keep pace when their view or admission was unavailable.
void GameSession::HoldUnsteppedBodies(std::uint64_t tick) {
    for (const auto& participant : m_bodyParticipants) {
        if (!participant.biped) {
            if (m_lastBodyStep.status != body::StepStatus::Refused)
                continue;
            const auto& outcomes = m_lastBodyStep.outcomes;
            const auto at = std::ranges::find(outcomes, participant.key, &body::BodyOutcome::key);
            if (at == outcomes.end() || at->disposition != body::BodyDisposition::Refused)
                continue;
        }
        auto* entry = m_bodyRoster.Find(participant.key);
        if (!entry || entry->ledger.next_tick() != tick) {
            continue;
        }
        auto held = entry->ledger.Resolve(
            [](const body::LegalityQuery&) { return body::LegalityVerdict::Wait(); });
        held.next.velocity_mm_s = {};
        if (participant.biped && !luminumbra::game::PrepareBipedHold(
                                     *participant.biped->profile, entry->ledger.state(), held))
            continue;
        if (entry->ledger.Commit(std::move(held))) {
            std::erase_if(entry->pending,
                          [tick](const body::BodyImpulse& impulse) { return impulse.tick < tick; });
            if (entry->held_ticks != std::numeric_limits<std::uint32_t>::max()) {
                ++entry->held_ticks;
            }
            m_bodyTrace.max_held_ticks = std::max(m_bodyTrace.max_held_ticks, entry->held_ticks);
        }
    }
}

std::vector<body::BodyState>
GameSession::ForecastBody(const body::BodyKey& key, std::span<const body::BodyIntentV1> commands) {
    std::vector<body::BodyState> states;
    const auto* participant = FindBodyParticipant(key);
    const auto* real = m_bodyRoster.Find(key);
    if (commands.empty() || !participant || !participant->biped || !real || !m_physicsSystem) {
        return states;
    }
    // The view of the newest tick still shows the ground. After an edit it does not.
    auto token = static_cast<body::OwnerToken>(std::ranges::find(m_bodyViewOwners, key) -
                                               m_bodyViewOwners.begin());
    const auto* view = BodyCollisionView();
    if (!view || !view->frozen || !BodyMediumView() || token >= m_bodyViewOwners.size()) {
        const auto& state = real->ledger.state();
        const auto scene = std::make_unique<body::CandidateSet>();
        body::WorkBudget work;
        if (!SampleBodyScene(body::PathBoxOf(state, real->shapes, kBodyGatherMarginMm),
                             MillimetresToMetres(state.position_mm),
                             *scene,
                             work) ||
            !BodyMediumView()) {
            return states;
        }
        token = 0;
    }
    const auto lease = m_bodyView->lease;
    const auto gather =
        [&](const body::PathBox& box, body::CandidateSet& set, body::WorkBudget& budget) {
            body::GatherBox around;
            around.min = MillimetresToMetres(box.min_mm);
            around.max = MillimetresToMetres(box.max_mm);
            const auto fault =
                Systems::gather_sweep_candidates(*m_physicsSystem, lease, around, set, budget);
            return fault == body::SweepFault::None
                       ? Residents::Gather(PlacedResidents(), box, set, budget)
                       : fault;
        };
    // The modules check that water was read for the tick they step.
    auto medium = *BodyMediumView();
    auto label = lease;

    body::BodyRegistry alone;
    body::BodyEntry copy(real->ledger.state(), real->shapes);
    copy.ledger = body::IntentLedger(real->ledger.state(), real->ledger.verb_support());
    copy.profile = real->profile;
    copy.pending = real->pending;
    if (!alone.Add(std::move(copy))) {
        return states;
    }
    auto& entry = alone.entries().front();
    const auto links = BodyCommandLinks();
    const auto valid = [&](const body::BodyEdge& edge) {
        return links.Valid(entry, edge);
    };
    luminumbra::game::BipedRoster bipeds;
    auto load = participant->load;
    load.condition = participant->condition;
    states.reserve(commands.size());
    for (auto command : commands) {
        const auto tick = entry.ledger.next_tick();
        command.tick = tick;
        medium.tick = label.tick = tick;
        medium.content_hash = body::HashMedium(medium);
        bipeds.Enter(CombatScene({}, {}));
        if (entry.ledger.Admit(command, valid).status != body::AdmitStatus::Accepted ||
            !bipeds.Add(entry, participant->biped, load, medium, label, token, gather)) {
            break;
        }
        body::StepHooks hooks;
        bipeds.Bind(hooks);
        const auto step = body::StepBodies(alone, tick, hooks);
        bipeds.End();
        if (step.status != body::StepStatus::Published || step.isolated != 0) {
            break;
        }
        states.push_back(entry.ledger.state());
    }
    return states;
}

void GameSession::ValidateBodyCommands(std::uint64_t tick, body::BodyStepResult* step) {
    const auto links = BodyCommandLinks();
    for (auto& entry : m_bodyRoster.entries()) {
        auto& ledger = entry.ledger;
        const auto& state = ledger.state();
        if (state.ledger.queue.empty() && state.ledger.releases.empty() &&
            !ledger.buffered_commands())
            continue;
        const auto valid = [&](const body::BodyEdge& edge) {
            return links.Valid(entry, edge);
        };
        if (!ledger.RefuseInvalid(valid, tick) || !step)
            continue;
        const auto at = std::ranges::find(step->published, state.key, &body::BodyPublication::key);
        if (at != step->published.end())
            at->UpdateLedger(state.ledger);
    }
}

void GameSession::StepBodyRoster(std::uint64_t tick,
                                 const luminumbra::ai::CreatureTickAdmission* admission) {
    if (m_bodyRoster.empty()) {
        m_strikes.clear();
        return;
    }
    for (auto& participant : m_bodyParticipants)
        participant.water_level.reset();
    const auto run_hook = [&](const auto& hook) {
        if (!hook)
            return;
        if (!m_bodyTickHooks.reads_plants_only)
            m_grownTrunks.RequireScan();
        hook(tick);
        if (m_grownTrunks.has_edits() && !PublishGrownTrunks())
            throw SimulationSchedule::PlantPublicationFailure{};
    };
    run_hook(m_bodyTickHooks.before);
    StepReadyBodies(tick, admission);
    if (m_sessionPlayers) {
        m_sessionPlayers->m_actions.Settle(m_bodyCombat, PlacedContainers());
    }
    ClearHandRequests();
    m_strikes.clear();
    HoldUnsteppedBodies(tick);
    // Both a failed launch and a failed placement change the set of valid
    // targets. Observe the host outcome before publishing to hooks or peers.
    ValidateBodyCommands(tick, &m_lastBodyStep);
    if (m_lastBodyStep.status == body::StepStatus::Published)
        m_bodyTrace.publication_hash =
            (m_bodyTrace.publication_hash ^ body::HashPublications(m_lastBodyStep.published)) *
            1099511628211ull;
    run_hook(m_bodyTickHooks.after);
}

void GameSession::StepReadyBodies(std::uint64_t tick,
                                  const luminumbra::ai::CreatureTickAdmission* admission) {
    ++m_bodyTrace.dispatches;
    const auto dt = m_simulationClock.fixed_dt();
    m_bodyCombat = {};
    // A command of this tick can edit the terrain after the view was reserved. The bodies
    // then step against the ground as it is now.
    if (m_bodyView && m_physicsSystem && !m_physicsSystem->collision_lease_valid(m_bodyView->lease))
        (void)PrepareBodyRosterView(tick);
    // The read point: the rigid step has run, so the explicit solids freeze now.
    const body::PreparedCollisionView* view = nullptr;
    if (FreezeBodyView() == body::Refusal::None) {
        view = BodyCollisionView();
    }
    if (view == nullptr || !view->frozen || view->tick != tick || !m_physicsSystem) {
        ++m_bodyTrace.view_unavailable;
        m_lastBodyStep = {};
        return;
    }
    const body::CollisionLease lease = m_bodyView->lease;

    body::StepHooks hooks;
    // Seal each eligible NPC's final wish once before Read, in the frozen
    // roster's key order. Prediction only needs the resulting commands.
    auto& eligible = m_bodyView->eligible;
    eligible.clear();
    eligible.reserve(m_bodyViewOwners.size());
    for (std::size_t index = 0; index < m_bodyViewOwners.size(); ++index) {
        if (index >= view->owner_count || view->owners[index].token != index ||
            view->owners[index].state != body::OwnerState::Covered) {
            continue;
        }
        const auto& key = m_bodyViewOwners[index];
        const auto participant = std::ranges::find(m_bodyParticipants, key, &BodyParticipant::key);
        if (participant == m_bodyParticipants.end())
            continue;
        // Completion may replace the collision view altogether. Keep the sampled level
        // with its owner and measure against the settled feet, including absent water.
        const auto& sample = m_bodyView->medium.samples[index];
        if (sample.water.status != body::FieldStatus::Unavailable)
            participant->water_level = sample.water.level;
        auto* entry = m_bodyRoster.Find(key);
        if (!entry || entry->ledger.next_tick() != tick) {
            continue;
        }
        const auto entity = participant->entity;
        if (entity != entt::null &&
            (!m_registry.valid(entity) || (admission && !admission->Allows(entity)) ||
             (m_transientWorld &&
              !luminumbra::ai::SubmitCreatureIntent(
                  m_registry,
                  entity,
                  *entry,
                  luminumbra::ai::GrowthSpeedOf(m_registry,
                                                entity,
                                                m_speciesTable.get(),
                                                m_reproductionTuning.NaturalLifetimes()))))) {
            continue;
        }
        eligible.push_back(key);
    }
    const auto gather_box =
        [&](const body::PathBox& box, body::CandidateSet& set, body::WorkBudget& budget) {
            body::GatherBox gather;
            gather.min = MillimetresToMetres(box.min_mm);
            gather.max = MillimetresToMetres(box.max_mm);
            const auto fault =
                Systems::gather_sweep_candidates(*m_physicsSystem, lease, gather, set, budget);
            return fault == body::SweepFault::None
                       ? Residents::Gather(PlacedResidents(), box, set, budget)
                       : fault;
        };
    // Biped owners freeze one complete read each. A body whose terrain or water
    // is not readable waits at its last state and does not refuse its neighbours.
    static const body::MediumView kNoMedium{};
    const auto* medium = BodyMediumView();
    const auto creatures = CombatTargets();
    const auto props = PropsForCombat();
    if (m_bipeds)
        m_bipeds->Enter(CombatScene(creatures, props));
    std::erase_if(eligible, [&](const body::BodyKey& key) {
        const auto* participant = FindBodyParticipant(key);
        if (!participant->biped) {
            return false;
        }
        const auto token = std::ranges::find(m_bodyViewOwners, key) - m_bodyViewOwners.begin();
        auto load = participant->load;
        load.condition = participant->condition;
        if (m_bipeds->Add(*m_bodyRoster.Find(key),
                          participant->biped,
                          load,
                          medium ? *medium : kNoMedium,
                          lease,
                          static_cast<body::OwnerToken>(token),
                          gather_box)) {
            return false;
        }
        ++m_bodyTrace.biped_waits;
        return true;
    });
    hooks.eligible = [&](const body::BodyKey& key) {
        return std::find(eligible.begin(), eligible.end(), key) != eligible.end();
    };
    hooks.candidates = [&](const body::BodyKey& key,
                           const body::BodyState& proposed,
                           body::CandidateSet& set,
                           body::WorkBudget& budget) {
        const body::BodyEntry* entry = m_bodyRoster.Find(key);
        if (entry == nullptr) {
            return body::SweepFault::UnknownGeometry;
        }
        body::PathBox box = body::PathBoxOf(proposed, entry->shapes, kBodyGatherMarginMm);
        // Include the full up/across/down stair sweep and standing headroom.
        constexpr std::int64_t extra = body::kLayerStepMm - kBodyGatherMarginMm;
        box.min_mm[1] -= extra;
        box.max_mm[1] += extra;
        return gather_box(box, set, budget);
    };
    hooks.pose = [&](const body::BodyKey& key,
                     const body::BodyState& state,
                     body::PoseBoundary boundary) {
        const BodyParticipant* participant = FindBodyParticipant(key);
        if (participant != nullptr && participant->entity != entt::null) {
            const std::uint64_t pose =
                boundary == body::PoseBoundary::Begin
                    ? luminumbra::animation::BodyOwnedPoseChecksum(m_registry, participant->entity)
                    : luminumbra::animation::BodyOwnedPosePreview(
                          m_registry, participant->entity, dt);
            if (pose != 0) {
                return pose;
            }
        }
        return body::DefaultPoseDigest(key, state, boundary);
    };

    // Include the final creature wishes and world edits since network admission.
    ValidateBodyCommands(tick);
    std::optional<std::vector<body::BodyKey>> refused;
    if (m_bipeds) {
        m_bipeds->Bind(hooks, /*host_validates_transfers=*/true);
        hooks.commit_attachments = [&](body::BodyState& state, body::SweepShapeSet& shapes) {
            if (!refused) {
                refused = ApplyHands(m_bipeds->combat());
            }
            const auto less = [](const auto& a, const auto& b) {
                return body::CompareKeys(a, b) < 0;
            };
            return std::ranges::binary_search(*refused, state.key, less) &&
                   m_bipeds->KeepHeld(state, shapes, m_bodyCombat);
        };
    }
    m_lastBodyStep = body::StepBodies(m_bodyRoster, tick, hooks);
    if (m_bipeds) {
        m_bipeds->End();
    }
    switch (m_lastBodyStep.status) {
        case body::StepStatus::Idle:
            ++m_bodyTrace.idle_steps;
            return;
        case body::StepStatus::Refused: {
            ++m_bodyTrace.refused_steps;
            m_bodyTrace.step_restarts += m_lastBodyStep.restarts;
            m_bodyTrace.contact_passes += m_lastBodyStep.contact_passes;
            // A refusal that repeats every tick is named once, not once per tick.
            const LoggedRefusal now{
                true, m_lastBodyStep.reason, m_lastBodyStep.fault, m_lastBodyStep.faulted};
            if (!m_loggedRefusal.valid || m_loggedRefusal.reason != now.reason ||
                m_loggedRefusal.fault != now.fault || !(m_loggedRefusal.faulted == now.faulted)) {
                m_loggedRefusal = now;
                ++m_bodyTrace.refusal_logs;
                LUMINUMBRA_CORE_WARN(
                    "Body step {} refused: reason {}, fault {}, body kind {} id {} generation {}.",
                    tick,
                    static_cast<int>(now.reason),
                    body::SweepFaultName(now.fault),
                    static_cast<int>(now.faulted.kind),
                    now.faulted.id,
                    now.faulted.generation);
            }
            return;
        }
        case body::StepStatus::Published:
            break;
    }
    m_loggedRefusal = {};
    for (const body::BodyOutcome& outcome : m_lastBodyStep.outcomes) {
        if (outcome.disposition != body::BodyDisposition::Published) {
            continue;
        }
        const auto it = std::ranges::find(m_loggedIsolations, outcome.key, &LoggedIsolation::key);
        if (outcome.isolation == body::Isolation::None) {
            if (it != m_loggedIsolations.end()) {
                m_loggedIsolations.erase(it);
            }
            continue;
        }
        const LoggedIsolation now{outcome.key, outcome.cause, outcome.fault, outcome.isolation};
        if (it != m_loggedIsolations.end() && it->cause == now.cause && it->fault == now.fault &&
            it->isolation == now.isolation) {
            continue;
        }
        if (it != m_loggedIsolations.end()) {
            *it = now;
        } else {
            if (m_loggedIsolations.size() >= body::kViewOwnerBudget) {
                m_loggedIsolations.erase(m_loggedIsolations.begin());
            }
            m_loggedIsolations.push_back(now);
        }
        ++m_bodyTrace.isolation_logs;
        LUMINUMBRA_CORE_WARN(
            "Body step {} isolated body kind {} id {} generation {}: isolation {}, cause {}, "
            "fault {}, held_ticks {}.",
            tick,
            static_cast<int>(outcome.key.kind),
            outcome.key.id,
            outcome.key.generation,
            body::IsolationName(outcome.isolation),
            static_cast<int>(outcome.cause),
            body::SweepFaultName(outcome.fault),
            outcome.held_ticks);
    }
    ++m_bodyTrace.published_steps;
    m_bodyTrace.isolated_bodies += m_lastBodyStep.isolated;
    m_bodyTrace.held_bodies += m_lastBodyStep.held;
    m_bodyTrace.max_held_ticks =
        std::max(m_bodyTrace.max_held_ticks, m_lastBodyStep.max_held_ticks);
    m_bodyTrace.step_restarts += m_lastBodyStep.restarts;
    m_bodyTrace.contact_passes += m_lastBodyStep.contact_passes;
    if (m_bipeds) {
        ApplyCombat(m_bodyCombat, tick);
    }
    // One settled commit, mirrored once per body in key order.
    for (const body::BodyPublication& publication : m_lastBodyStep.published) {
        const BodyParticipant* participant = FindBodyParticipant(publication.key);
        if (participant == nullptr) {
            continue;
        }
        const Vec3 feet = MillimetresToMetres(publication.anchor_mm);
        if (participant->slot != body::kNoHostSlot) {
            m_physicsSystem->set_avatar_frozen(participant->slot, true, feet);
        }
        if (participant->entity == entt::null || !m_registry.valid(participant->entity)) {
            continue;
        }
        if (m_transientWorld) {
            luminumbra::ai::MirrorCreatureStamina(m_registry, participant->entity, publication);
        }
        m_registry.patch<Components::TransformComponent>(
            participant->entity, [&](auto& transform) { transform.position = feet; });
        if (m_registry.all_of<luminumbra::animation::BodyOwnedPoseTag>(participant->entity)) {
            luminumbra::animation::SampleBodyOwnedPose(m_registry, participant->entity, dt);
            ++m_bodyTrace.pose_samples;
        }
    }
}

std::optional<Vec3> GameSession::DefaultSimulationSmokeAnchor() const {
    if (!m_worldSystem) {
        return std::nullopt;
    }
    // 81 fixed seams, <=34 paired terrain/water samples each, selected once at host boot.
    // The selected water ring spans the selected 512 m region boundary.
    const int resolution = m_waterHighResEnabled ? 16 : 8;
    const float cell = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(resolution);
    for (int z = -4; z <= 4; ++z) {
        for (int x = -4; x <= 4; ++x) {
            const float boundary = static_cast<float>(x * 512);
            const float centre_z = static_cast<float>(z * 512 + 8);
            const float left = m_worldSystem->GetTerrainHeightAt(boundary - 8.0f, centre_z);
            const float right = m_worldSystem->GetTerrainHeightAt(boundary + 8.0f, centre_z);
            if (m_worldSystem->WaterLevelAt(boundary - 8.0f, centre_z) > left + 0.25f &&
                m_worldSystem->WaterLevelAt(boundary + 8.0f, centre_z) > right + 0.25f) {
                for (int row = 0; row < resolution; ++row) {
                    const float edge_z =
                        static_cast<float>(z * 512) + (static_cast<float>(row) + 0.5f) * cell;
                    const float edge_left =
                        m_worldSystem->GetTerrainHeightAt(boundary - 0.5f * cell, edge_z);
                    const float edge_right =
                        m_worldSystem->GetTerrainHeightAt(boundary + 0.5f * cell, edge_z);
                    if (m_worldSystem->WaterLevelAt(boundary - 0.5f * cell, edge_z) >
                            edge_left + 0.25f &&
                        m_worldSystem->WaterLevelAt(boundary + 0.5f * cell, edge_z) >
                            edge_right + 0.25f) {
                        return Vec3(boundary - 8.0f, std::max(left, right) + 2.0f, centre_z);
                    }
                }
            }
        }
    }
    return std::nullopt;
}
int GameSession::SimulationSmokeWetRegionSeamPairs(const Vec3& anchor) const {
    if (!m_worldSystem || !ActiveRegionLedger::valid_anchor(anchor)) {
        return 0;
    }
    const auto coords = Systems::SHIELD_WorldSystem::world_to_chunk_coords({anchor.x, 0, anchor.z});
    if (coords.x >= Chunk::kPackedMaxXz || (coords.x + 1) % (512 / CHUNK_SIZE_X) != 0) {
        return 0;
    }
    // Called once after a smoke batch, never per tick: two canonical lookups may
    // read at most two committed columns. Loading storage belongs to a worker and
    // must not be inspected. Fresh smoke grids have at most 16 rows.
    const auto left = m_worldSystem->find_authoritative_chunk(coords);
    const auto right = m_worldSystem->find_authoritative_chunk({coords.x + 1, 0, coords.z});
    if (!left || !right || left->get_state() == ChunkState::Loading ||
        right->get_state() == ChunkState::Loading || !left->has_water_authority() ||
        !right->has_water_authority()) {
        return 0;
    }
    const int resolution = left->current_water_resolution.load();
    if ((resolution != 8 && resolution != 16) ||
        right->current_water_resolution.load() != resolution || !left->has_complete_water_state() ||
        !right->has_complete_water_state()) {
        return 0;
    }
    const auto side = static_cast<std::size_t>(resolution);
    int wet_pairs = 0;
    for (std::size_t row = 0; row < side; ++row) {
        wet_pairs += left->water_depth_mm[row * side + side - 1] > 0 &&
                     right->water_depth_mm[row * side] > 0;
    }
    return wet_pairs;
}
void GameSession::NotifyGroundObjectEdit(const Vec3& position) {
    if (!m_activeRegionsEnabled)
        return;
    if (!ActiveRegionLedger::valid_anchor(position)) {
        ++m_regionInputRejections.edits;
        return;
    }
    try {
        m_activeRegionLedger.mark_edited(ActiveRegionLedger::region_at(position), m_worldClock);
    } catch (const std::length_error& error) {
        LatchRegionFault(m_worldClock.tick(), error.what());
    } catch (const std::invalid_argument&) {
        ++m_regionInputRejections.edits;
    }
}
void GameSession::PinActiveRegion(RegionKey key, bool pinned) {
    if (!m_activeRegionsEnabled)
        return;
    try {
        m_activeRegionLedger.pin(key, pinned, m_worldClock);
    } catch (const std::length_error& error) {
        LatchRegionFault(m_worldClock.tick(), error.what());
    } catch (const std::invalid_argument&) {
        ++m_regionInputRejections.pins;
    }
}
void GameSession::RecordActiveRegionWork(RegionWork work) {
    if (m_activeRegionsEnabled && !m_regionFault) {
        // Reports from callbacks after publication feed the next scheduler pass.
        const bool published =
            m_foliageStep && m_foliageStep->published_tick == m_worldClock.tick();
        if (m_simulationBatchInProgress && !published &&
            m_activeRegionLedger.records().contains(work.key))
            m_regionCompletedWork.push_back(work);
        else
            // Unknown records retain the scheduler's normal rejection accounting.
            m_regionWork.push_back(work);
    }
}

namespace {

float GroundSampleMetres(std::int64_t mm) {
    // The adjacent interior floats are exact. Accepted millimetres can round to the boundary.
    constexpr float limit = 16777215.0f;
    return std::clamp(static_cast<float>(mm) / 1000.0f, -limit, limit);
}

std::string GroundEventPayload(const GroundObject& object) {
    return std::to_string(object.id) + "," + std::to_string(object.type) + "," +
           std::to_string(object.x_mm) + "," + std::to_string(object.y_mm) + "," +
           std::to_string(object.z_mm);
}

std::size_t UnsignedDigits(std::uint64_t value) {
    std::size_t digits = 1;
    while (value >= 10) {
        value /= 10;
        ++digits;
    }
    return digits;
}

std::size_t SignedDigits(std::int64_t value) {
    const bool negative = value < 0;
    const auto magnitude = negative ? static_cast<std::uint64_t>(-(value + 1)) + 1u
                                    : static_cast<std::uint64_t>(value);
    return (negative ? 1u : 0u) + UnsignedDigits(magnitude);
}

// Exact lower bound on SimulationEvent::canonical_bytes().size() + 1 for a "ground.spawned"
// event before y_mm is known (y_mm contributes at least 1 digit).
std::size_t
MinGroundSpawnEventBytes(std::uint64_t tick, std::uint64_t sequence, const GroundObject& object) {
    // {"tick":,"lane":0,"sequence":,"topic":"ground.spawned","payload":",,,,0"} + ','
    constexpr std::size_t kFixedBytes = 74;
    return kFixedBytes + UnsignedDigits(tick) + UnsignedDigits(sequence) +
           UnsignedDigits(object.id) + UnsignedDigits(object.type) + SignedDigits(object.x_mm) +
           SignedDigits(object.z_mm);
}

} // namespace

std::optional<std::int64_t> GameSession::GroundHeightMm(const GroundObject& object) {
    if (object.x_mm <= -GroundObjectStore::kMaxCoordinateMm ||
        object.x_mm >= GroundObjectStore::kMaxCoordinateMm ||
        object.z_mm <= -GroundObjectStore::kMaxCoordinateMm ||
        object.z_mm >= GroundObjectStore::kMaxCoordinateMm ||
        object.y_mm <= -GroundObjectStore::kMaxVerticalMm ||
        object.y_mm >= GroundObjectStore::kMaxVerticalMm)
        return std::nullopt;
    ++m_groundTerrainSamples;
    const float x = GroundSampleMetres(object.x_mm);
    const float z = GroundSampleMetres(object.z_mm);
    const float height = m_worldSystem->GetTerrainHeightAt(x, z);
    if (!std::isfinite(height) || std::abs(height) >= 1048576.0f)
        return std::nullopt;
    const auto result = m_worldSystem->ground_object_surface(
        object.x_mm, object.y_mm, object.z_mm, static_cast<double>(height) * 1000.0);
    if (result.status == SimulationTerrain::Status::Surface)
        return result.y_mm;
    if (result.status != SimulationTerrain::Status::NoSurface && !m_regionFault.has_value())
        LatchRegionFault(m_worldClock.tick(), "ground terrain authority unavailable");
    return std::nullopt;
}

std::optional<std::int64_t>
GameSession::GroundBelowMm(const std::array<std::int64_t, 3>& position_mm) {
    if (!m_worldSystem)
        return std::nullopt;
    GroundObject probe;
    probe.x_mm = position_mm[0];
    probe.y_mm = position_mm[1];
    probe.z_mm = position_mm[2];
    return GroundHeightMm(probe);
}

namespace {
bool SettleGroundObjectOnTerrain(GroundObject& object, std::optional<std::int64_t> height) {
    if (object.settled())
        return true;
    if (!height.has_value() || *height <= -GroundObjectStore::kMaxVerticalMm ||
        *height >= GroundObjectStore::kMaxVerticalMm)
        return false;
    object.y_mm = *height;
    object.flags = static_cast<std::uint16_t>(object.flags | GroundObject::kSettled);
    return true;
}

} // namespace

std::uint64_t GameSession::SpawnGroundObject(std::uint32_t type,
                                             std::int64_t x_mm,
                                             std::int64_t y_mm,
                                             std::int64_t z_mm,
                                             std::uint64_t despawn_after,
                                             std::uint32_t payload,
                                             std::optional<Containers::ItemState> state) {
    return SpawnGroundObjectWithFlags(
        type, x_mm, y_mm, z_mm, despawn_after, payload, 0, std::move(state));
}

std::uint64_t GameSession::SpawnPlacedGroundObject(std::uint32_t type,
                                                   std::int64_t x_mm,
                                                   std::int64_t y_mm,
                                                   std::int64_t z_mm,
                                                   std::uint32_t payload) {
    return SpawnGroundObjectWithFlags(
        type, x_mm, y_mm, z_mm, 0, payload, GroundObject::kSettled, std::nullopt);
}

std::uint64_t GameSession::SpawnGroundObjectWithFlags(std::uint32_t type,
                                                      std::int64_t x_mm,
                                                      std::int64_t y_mm,
                                                      std::int64_t z_mm,
                                                      std::uint64_t despawn_after,
                                                      std::uint32_t payload,
                                                      std::uint16_t flags,
                                                      std::optional<Containers::ItemState> state) {
    if (!m_activeRegionsEnabled)
        return 0;
    if (despawn_after > std::numeric_limits<std::uint32_t>::max()) {
        ++m_regionInputRejections.ground_spawns;
        return 0;
    }
    const std::uint64_t tick = m_worldClock.tick();
    // Probe candidate: the real id is allocated only once the candidate is accepted.
    GroundObject candidate;
    candidate.id = 1;
    candidate.type = type;
    candidate.x_mm = x_mm;
    candidate.y_mm = y_mm;
    candidate.z_mm = z_mm;
    candidate.spawn_tick = tick;
    candidate.despawn_after = static_cast<std::uint32_t>(despawn_after);
    candidate.payload = payload;
    // A new ground id need not mean a new item. Taking a batch from storage keeps its date.
    const auto* catalogue = Items();
    const auto* definition = catalogue ? catalogue->FindByType(type) : nullptr;
    if (state) {
        candidate.state = *state;
    } else if (definition) {
        candidate.state = definition->NewState(tick);
    }
    // Tools and cells are individual items; they never expire on the ground.
    if (definition && (definition->kind == luminumbra::game::ItemKind::Tool ||
                       definition->kind == luminumbra::game::ItemKind::Cell)) {
        candidate.despawn_after = 0;
    }
    candidate.flags = flags; // kSettled keeps the given height (see SettleGroundObjectOnTerrain)
    if (!m_worldSystem || m_regionFault.has_value() ||
        m_groundObjects.size() >= GroundObjectStore::kMaxObjects ||
        m_simulationEventBus.next_sequence() == std::numeric_limits<std::uint64_t>::max() ||
        !ValidItemAt(candidate, catalogue, tick)) {
        ++m_regionInputRejections.ground_spawns;
        return 0;
    }
    // Restrict new placements before allocating an ID. Restored objects keep their
    // saved ownership even if they have since moved across a biome boundary.
    if (m_worldSystem->biome_table().has_cultures()) {
        const auto* kit =
            m_worldSystem->CultureAt(GroundSampleMetres(x_mm), GroundSampleMetres(z_mm));
        if (kit && std::none_of(kit->items.begin(), kit->items.end(), [type](const auto& item) {
                return luminumbra::game::ItemTypeId(item) == type;
            })) {
            ++m_regionInputRejections.ground_spawns;
            return 0;
        }
    }
    // A resting object keeps its height, so there is nothing to look up.
    const auto height =
        candidate.settled() ? std::optional<std::int64_t>{} : GroundHeightMm(candidate);
    if (m_regionFault.has_value())
        return 0;
    std::uint64_t id = 0;
    try {
        if (!m_activeRegionLedger.allocate_persistent_id(id)) {
            LatchRegionFault(tick, "persistent id space exhausted");
            return 0;
        }
    } catch (const std::length_error& error) {
        LatchRegionFault(tick, error.what());
        return 0;
    }
    // A failure from here on still consumes the id.
    candidate.id = id;
    if (!m_activeRegionLedger.can_activate(GroundObjectStore::region_of(candidate))) {
        ++m_regionInputRejections.ground_spawns;
        return 0;
    }
    SettleGroundObjectOnTerrain(candidate, height);
    const luminumbra::simulation::SimulationEvent notification{tick,
                                                               0,
                                                               m_simulationEventBus.next_sequence(),
                                                               "ground.spawned",
                                                               GroundEventPayload(candidate)};
    const auto notification_bytes =
        PendingGroundBytes() + notification.canonical_bytes().size() + 1;
    GroundObjectStore::Reservation reserved;
    if (!m_continuationOptions.body_plan) {
        for (const auto& grip : m_bodyCustody)
            if (grip.retained)
                reserved.Hold(*grip.retained);
    }
    if (m_sessionPlayers) {
        for (const auto& drop : m_sessionPlayers->actions().WaitingDrops())
            reserved.Hold(drop);
    }
    if (!m_groundObjects.insert(candidate, notification_bytes, reserved)) {
        ++m_regionInputRejections.ground_spawns;
        return 0;
    }
    if (!ActivateGroundRegion(candidate)) {
        m_groundObjects.erase(id);
        return 0;
    }
    m_simulationEventBus.publish(tick, notification.topic, notification.payload);
    return id;
}

bool GameSession::EditTerrain(const Vec3& centre, float radius, bool fill) {
    if (!m_worldSystem || !m_worldSystem->PrepareTerrainVoxelEdit(centre, radius))
        return false;
    // Track generated dry y==0 chunks before the edit so only chunks whose SDF actually
    // transitioned from GeneratedCurrentParams to LoadedOrEdited receive water authority.
    std::vector<std::shared_ptr<Chunk>> generated_dry;
    if (m_waterSystem && m_worldSystem->durable_residency()) {
        const IVec3 lo =
            Systems::SHIELD_WorldSystem::world_to_chunk_coords(centre - Vec3(radius + 1.0f));
        const IVec3 hi = Systems::SHIELD_WorldSystem::world_to_chunk_coords(centre + Vec3(radius));
        if (lo.y <= 0 && hi.y >= 0) {
            for (int cz = lo.z; cz <= hi.z; ++cz) {
                for (int cx = lo.x; cx <= hi.x; ++cx) {
                    const auto chunk = m_worldSystem->find_streamed_chunk({cx, 0, cz});
                    if (chunk &&
                        chunk->sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
                        !chunk->has_water_authority() && !chunk->has_water_sim.load() &&
                        !chunk->is_water_state_dirty() && chunk->water_revision() == 0 &&
                        Persistence::HasValidWaterColumnState(*chunk)) {
                        generated_dry.push_back(chunk);
                    }
                }
            }
        }
    }
    if (m_worldSystem->EditTerrainVoxel(centre, radius, fill, m_physicsSystem.get()) <= 0)
        return false;
    for (const auto& chunk : generated_dry) {
        if (chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited &&
            !chunk->has_water_authority() && !chunk->has_water_sim.load() &&
            !chunk->is_water_state_dirty() && chunk->water_revision() == 0 &&
            Persistence::HasValidWaterColumnState(*chunk)) {
            chunk->set_water_authority();
        }
    }
    NotifyGroundObjectEdit(centre);
    return true;
}

std::optional<GroundObject> GameSession::TakeGroundObject(std::uint64_t id) {
    const auto* found = m_groundObjects.find(id);
    if (!m_activeRegionsEnabled || m_regionFault.has_value() || !found ||
        m_simulationEventBus.next_sequence() == std::numeric_limits<std::uint64_t>::max())
        return std::nullopt;
    const GroundObject object = *found;
    m_groundObjects.erase(id);
    if (IsSimulationTickBoundary())
        ValidateBodyCommands(GetSimulationTickCount());
    // Ground objects have an identity but no registry entity.
    m_simulationSchedule->components.Forget(id);
    m_simulationEventBus.publish(
        m_worldClock.tick(), "ground.despawned", GroundEventPayload(object));
    return object;
}

bool GameSession::ReturnGroundObject(GroundObject object) {
    object.flags = 0;
    return PutGroundObject(object);
}

bool GameSession::RestGroundObject(GroundObject object) {
    object.flags = GroundObject::kSettled;
    return PutGroundObject(object);
}

// An object that was placed on purpose never ages while it lies in its place (despawn_after is
// 0). Once a hand has had it, it is an ordinary item again: it ages out like one that was
// dropped. Every way an item leaves a hand and enters the ground store calls this: Return and
// Rest through PutGroundObject, and so does a departing body's grip (SessionActions::Depart
// returns it with ReturnGroundObject).
void GameSession::AgeLikeDropped(GroundObject& object) const {
    if (object.despawn_after != 0)
        return;
    const auto* definition = m_items ? m_items->FindByType(object.type) : nullptr;
    if (definition && definition->despawn_after != 0 &&
        definition->Accepts(object.state, definition->despawn_after)) {
        object.despawn_after = definition->despawn_after;
        object.active_age = 0;
    }
}

std::size_t GameSession::PendingGroundBytes() const {
    return m_simulationEventBus.pending_bytes("ground.spawned") +
           m_simulationEventBus.pending_bytes("ground.despawned");
}

bool GameSession::GroundAcceptsAnyObject() const {
    if (!m_activeRegionsEnabled || !m_worldSystem || m_regionFault.has_value() ||
        m_simulationEventBus.next_sequence() == std::numeric_limits<std::uint64_t>::max()) {
        return false;
    }
    const auto min_event = MinGroundSpawnEventBytes(m_worldClock.tick(),
                                                    m_simulationEventBus.next_sequence(),
                                                    GroundObject{.id = 1, .type = 1});
    return m_groundObjects.can_fit_any(PendingGroundBytes() + min_event);
}

bool GameSession::GroundAcceptsObject(GroundObject object) const {
    if (m_groundObjects.size() >= GroundObjectStore::kMaxObjects || !m_activeRegionsEnabled ||
        !m_worldSystem || m_regionFault.has_value() ||
        m_simulationEventBus.next_sequence() == std::numeric_limits<std::uint64_t>::max() ||
        !ValidItemAt(object, Items(), m_worldClock.tick())) {
        return false;
    }
    AgeLikeDropped(object);
    const auto tick = m_worldClock.tick();
    const auto sequence = m_simulationEventBus.next_sequence();
    return m_groundObjects.can_fit(
               object, PendingGroundBytes() + MinGroundSpawnEventBytes(tick, sequence, object)) &&
           m_activeRegionLedger.can_activate(GroundObjectStore::region_of(object));
}

bool GameSession::PutGroundObject(GroundObject object) {
    if (m_groundObjects.size() >= GroundObjectStore::kMaxObjects || !m_activeRegionsEnabled ||
        !m_worldSystem || m_regionFault.has_value() ||
        m_simulationEventBus.next_sequence() == std::numeric_limits<std::uint64_t>::max() ||
        !ValidItemAt(object, Items(), m_worldClock.tick())) {
        return false;
    }
    AgeLikeDropped(object);
    const auto tick = m_worldClock.tick();
    const auto sequence = m_simulationEventBus.next_sequence();
    const auto pending_bytes = m_simulationEventBus.pending_bytes("ground.spawned") +
                               m_simulationEventBus.pending_bytes("ground.despawned");
    if (!m_groundObjects.can_fit(
            object, pending_bytes + MinGroundSpawnEventBytes(tick, sequence, object))) {
        return false;
    }
    const auto height = GroundHeightMm(object);
    if (m_regionFault.has_value() ||
        !m_activeRegionLedger.can_activate(GroundObjectStore::region_of(object)))
        return false;
    SettleGroundObjectOnTerrain(object, height);
    const luminumbra::simulation::SimulationEvent notification{
        tick, 0, sequence, "ground.spawned", GroundEventPayload(object)};
    const auto notification_bytes =
        PendingGroundBytes() + notification.canonical_bytes().size() + 1;
    if (!m_groundObjects.insert(object, notification_bytes))
        return false;
    if (!ActivateGroundRegion(object)) {
        m_groundObjects.erase(object.id);
        return false;
    }
    m_simulationEventBus.publish(tick, notification.topic, notification.payload);
    return true;
}

std::uint64_t GameSession::SpawnGroundObject(std::uint32_t type,
                                             Vec3 position,
                                             std::uint32_t despawn_after,
                                             std::uint32_t payload) {
    if (!m_activeRegionsEnabled)
        return 0;
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z) ||
        std::abs(static_cast<double>(position.x)) >= 16777216.0 ||
        std::abs(static_cast<double>(position.z)) >= 16777216.0 ||
        std::abs(static_cast<double>(position.y)) >= 1048576.0) {
        ++m_regionInputRejections.ground_spawns;
        return 0;
    }
    return SpawnGroundObject(type,
                             std::llround(static_cast<double>(position.x) * 1000.0),
                             std::llround(static_cast<double>(position.y) * 1000.0),
                             std::llround(static_cast<double>(position.z) * 1000.0),
                             despawn_after,
                             payload);
}

bool GameSession::ActivateGroundRegion(const GroundObject& object) {
    try {
        m_activeRegionLedger.activate_owned(GroundObjectStore::region_of(object), m_worldClock);
        return true;
    } catch (const std::length_error& error) {
        LatchRegionFault(m_worldClock.tick(), error.what());
    } catch (const std::invalid_argument&) {
        ++m_regionInputRejections.edits;
    }
    return false;
}

void GameSession::AdvanceGroundObjects(std::uint64_t tick) {
    if (m_groundObjects.empty())
        return;
    ++m_groundObjectAdvanceCount;
    // The ledger emits each map key at most once. Collect only owned due regions in key order;
    // the schedule's rank/proximity order stays intact and needs no copy, sort or deduplication.
    std::map<RegionKey, std::uint64_t> due;
    std::map<std::uint64_t, std::optional<std::int64_t>> heights;
    std::uint64_t despawn_count = 0;
    for (const RegionKey key : m_regionSchedule.due) {
        const auto processed = static_cast<std::uint64_t>(m_groundObjects.region_size(key));
        if (processed == 0)
            continue;
        due.emplace(key, processed);
        m_groundObjects.for_each_in_region(key, [&](const GroundObject& object) {
            if (object.despawn_after != 0 && object.active_age == object.despawn_after - 1) {
                ++despawn_count;
            }
            if (!object.settled()) {
                heights.emplace(object.id, GroundHeightMm(object));
            }
        });
    }
    if (m_regionFault.has_value())
        return;
    if (despawn_count >
        std::numeric_limits<std::uint64_t>::max() - m_simulationEventBus.next_sequence()) {
        LatchRegionFault(tick, "Simulation event sequence exhausted");
        return;
    }
    const auto settle = [&heights](GroundObject& object) {
        return SettleGroundObjectOnTerrain(object, heights.at(object.id));
    };
    for (const auto& [key, processed] : due) {
        const GroundObjectStore::AgeResult result = m_groundObjects.age_region(key, settle);
        m_regionCompletedWork.push_back(RegionWork{key, 0, processed, 0, 0});
        for (const GroundObject& object : result.despawned) {
            // Ground objects have an identity but no registry entity.
            m_simulationSchedule->components.Forget(object.id);
            m_simulationEventBus.publish(tick, "ground.despawned", GroundEventPayload(object));
        }
    }
}

void GameSession::AttachRegionEditObserver() {
    if (m_activeRegionsEnabled && m_worldSystem) {
        m_worldSystem->set_durable_residency(true);
        m_worldSystem->set_parked_bytes_limit(m_parkedBytesLimit);
        auto reader = std::make_shared<Persistence::WorldSaveService::ChunkReader>();
        m_worldSystem->set_durable_chunk_loader(
            [this, reader](const IVec3& coords) {
                const auto directory =
                    m_regionDurableDirectory.empty() ? GetWorldSaveDir() : m_regionDurableDirectory;
                const auto result = Persistence::WorldSaveService::read_chunk(
                    directory, coords, m_regionRequiresIndex, reader.get());
                if (result.status != Persistence::WorldSaveService::ChunkReadStatus::Found)
                    throw std::runtime_error(
                        result.error.empty() ? "expected durable chunk is missing" : result.error);
                return result.chunk;
            },
            [this](const std::string& error) { LatchRegionFault(m_worldClock.tick(), error); });
        m_worldSystem->SetVoxelEditObserver([this](const IVec3& chunk) {
            int x = 0, z = 0;
            Persistence::WorldSaveService::region_coords_for_chunk(chunk, x, z);
            try {
                m_activeRegionLedger.mark_edited({x, z}, m_worldClock);
            } catch (const std::length_error& error) {
                LatchRegionFault(m_worldClock.tick(), error.what());
            } catch (const std::invalid_argument&) {
                ++m_regionInputRejections.edits;
            }
        });
        // A frozen digest no longer describes a region whose water authority moved.
        m_worldSystem->SetWaterAuthorityObserver([this](const IVec3& chunk) {
            int x = 0, z = 0;
            Persistence::WorldSaveService::region_coords_for_chunk(chunk, x, z);
            m_activeRegionLedger.wake_frozen({x, z});
        });
    }
}

PersistenceStatus GameSession::GetPersistenceStatus() const {
    PersistenceStatus status;
    if (!m_activeRegionsEnabled || !m_worldSystem)
        return status;
    const auto parking = m_worldSystem->parking_status();
    status.parked_count = parking.parked_count;
    status.parked_bytes = parking.parked_bytes;
    status.oldest_parked_tick = parking.oldest_parked_tick;
    status.last_save_tick = m_lastSaveTick;
    status.last_save_ms = m_lastSaveMs;
    status.failures = m_saveFailures;
    status.save_requested = parking.save_requested;
    return status;
}

bool GameSession::PersistenceSaveRequested() const {
    if (!m_activeRegionsEnabled || !m_worldSystem || !m_worldSystem->persistence_save_requested())
        return false;
    if (m_lastSaveFailureTick >= 0 &&
        static_cast<std::int64_t>(GetSimulationTickCount()) <
            m_lastSaveFailureTick + static_cast<std::int64_t>(kSaveRetryTicks))
        return false;
    return true;
}

bool GameSession::PersistenceAutosaveDue() {
    if (!m_activeRegionsEnabled || !m_worldSystem)
        return false;
    const auto tick = static_cast<std::int64_t>(GetSimulationTickCount());
    if (m_lastSaveTick < 0) {
        m_lastSaveTick = tick; // first observation is the baseline, not a save
        return false;
    }
    if (m_lastSaveFailureTick >= 0 &&
        tick < m_lastSaveFailureTick + static_cast<std::int64_t>(kSaveRetryTicks))
        return false;
    return tick >= m_lastSaveTick + static_cast<std::int64_t>(kAutosaveTicks);
}

void GameSession::ClearPersistenceSaveRequest() {
    if (m_worldSystem)
        m_worldSystem->clear_persistence_save_request();
}

void GameSession::SetParkedBytesLimit(std::size_t bytes) {
    m_parkedBytesLimit = bytes;
    if (m_activeRegionsEnabled && m_worldSystem)
        m_worldSystem->set_parked_bytes_limit(bytes);
}

void GameSession::RecordPersistenceSaveOutcome(bool ok,
                                               double elapsed_ms,
                                               std::uint64_t saved_tick) {
    if (!m_activeRegionsEnabled)
        return;
    if (m_worldSystem)
        m_worldSystem->note_persistence_outcome(ok);
    if (ok) {
        m_autosaveDeferred = false;
        m_lastSaveTick = static_cast<std::int64_t>(saved_tick);
        m_lastSaveMs = elapsed_ms;
        m_lastSaveFailureTick = -1;
    } else {
        ++m_saveFailures;
        m_lastSaveFailureTick = static_cast<std::int64_t>(GetSimulationTickCount());
    }
}

AuthorityHashState AuthorityHashState::Capture(const GameSession& session) {
    using Pending = Persistence::SimulationPendingState;
    AuthorityHashState result;
    if (!session.ActiveRegionsEnabled())
        return result;
    result.ecology = Persistence::WorldClockAuthority::CanonicalBytes(session.GetWorldClock()) +
                     session.GetActiveRegionLedger().canonical_bytes() +
                     session.GetGroundObjects().canonical_bytes() +
                     session.CaptureGroundNotifications().canonical_bytes() +
                     session.GetFieldPages().canonical_bytes();
    // The growth slot alone excludes inherited genes and durable owner stamps.
    // Use persistent IDs, never the transient registry handle, for these plants.
    const auto& registry = session.GetRegistry();
    const auto owned_plants =
        registry.view<const Components::PlantTag, const Components::PlantRegionComponent>();
    if (owned_plants.begin() != owned_plants.end()) {
        Ecs::EntityRegistrySnapshot plants;
        std::string error;
        if (!luminumbra::foliage::BuildPlantEntitySnapshot(registry, plants, error))
            throw std::runtime_error(error);
        result.ecology +=
            "|regional_plants:v1:" + Ecs::SerializeEntityRegistrySnapshotJson(std::move(plants));
    }
    const auto pending =
        Pending::capture(session.GetSimulationEventBus(), session.GetEnergyFieldState());
    // The ground projection already carries the shared cursor, even on exhaustion.
    if (!pending.events.empty())
        result.pending_events = pending.event_bytes();
    if (!pending.deposits.empty())
        result.pending_deposits = pending.deposit_bytes();
    return result;
}

std::string GameSession::ComputeChunkStateHash() {
    const auto result = CaptureAuthorityHashes({}, Persistence::AuthorityCaptureParts::Chunk);
    return result.capture ? result.capture->chunk : std::string();
}

Persistence::AuthorityCaptureResult
GameSession::CaptureAuthorityHashes(const std::string& entity_snapshot_json,
                                    Persistence::AuthorityCaptureParts parts,
                                    Persistence::AuthoritySubHashMask requested,
                                    Persistence::AuthorityHashWork* work) {
    using Persistence::AuthorityCaptureParts;
    using Persistence::AuthorityCaptureStatus;
    if (!Persistence::IsValidSubHashMask(requested)) {
        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
    }
    // The regional projection only feeds the chunk slot; scent, ecology and plant only
    // feed the composite. Consumers that discard them skip the work.
    const bool want_chunk = parts == AuthorityCaptureParts::All ||
                            parts == AuthorityCaptureParts::Composite ||
                            parts == AuthorityCaptureParts::Chunk;
    const bool want_composite =
        parts == AuthorityCaptureParts::All || parts == AuthorityCaptureParts::Composite;
    const bool want_sub = parts == AuthorityCaptureParts::All ||
                          parts == AuthorityCaptureParts::SubHashes ||
                          parts == AuthorityCaptureParts::StreamedAndSubHashes;
    if (!want_chunk && parts != AuthorityCaptureParts::SubHashes &&
        parts != AuthorityCaptureParts::StreamedAndSubHashes) {
        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
    }
    if (!m_worldSystem || !m_waterSystem) {
        return {AuthorityCaptureStatus::MissingCursor, std::nullopt};
    }
    // Ordinary scheduler faults may still be captured. An inconsistent collision
    // publication makes the entire world unusable, including its hashes and saves.
    if (!m_worldUsable || !IsSimulationTickBoundary()) {
        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
    }
    try {
        // Observation fences worker writes without publishing streaming work or settling
        // water ownership. Both belong to the host's simulation boundary: publishing here
        // would change chunk lifecycle state and make later captures depend on read order.
        m_worldSystem->quiesce_streaming_jobs_for_save();
        const auto cursor = m_worldSystem->CheckedWaterSimWindowCursor(m_waterSystem.get());
        if (!cursor) {
            return {AuthorityCaptureStatus::MissingCursor, std::nullopt};
        }
        WorldStreamingState state;
        for (const auto& chunk : m_worldSystem->snapshot_streamed_chunks()) {
            if (chunk && chunk->has_simulation_authority() &&
                chunk->get_state() == ChunkState::Loading) {
                return {AuthorityCaptureStatus::IncompleteOwner, std::nullopt};
            }
            state.insert_chunk(chunk);
        }
        std::optional<Persistence::AuthorityRegionDigests> projection;
        // Streamed/sub-hash captures never read regional owners or the save index.
        if (m_activeRegionsEnabled && want_chunk) {
            const auto keys = m_worldSystem->authority_region_keys();
            const auto directory =
                m_regionDurableDirectory.empty() ? GetWorldSaveDir() : m_regionDurableDirectory;
            std::optional<Persistence::RegionDigestOperation> operation;
            RunWorkerBoundary(m_jobSystem, "authority-digest-open", [&] {
                operation.emplace(directory, m_regionRequiresIndex);
            });
            // One entry per participating authority region, only at explicit hash capture.
            auto& regions = projection.emplace();
            regions.reserve(keys.size());
            for (const auto& [rx, rz] : keys) {
                const RegionKey key{rx, rz};
                Persistence::AuthorityRegionDigest input{key, 0};
                if (const auto stamp = FrozenAuthority::Stamp(m_activeRegionLedger, key)) {
                    input.digest = *stamp;
                } else {
                    auto inputs = m_worldSystem->region_digest_inputs(rx, rz);
                    inputs.require_index = m_regionRequiresIndex;
                    for (const auto& parked : inputs.parked) {
                        if (parked && parked->has_simulation_authority() &&
                            parked->get_state() == ChunkState::Loading) {
                            return {AuthorityCaptureStatus::IncompleteOwner, std::nullopt};
                        }
                    }
                    std::optional<Persistence::PreparedRegionDigest> prepared;
                    RunWorkerBoundary(m_jobSystem, "authority-digest-prepare", [&] {
                        if (operation) {
                            prepared = operation->prepare(key, inputs);
                        }
                    });
                    if (!prepared.has_value()) {
                        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
                    }
                    // Release decoded durable chunks before preparing the next region.
                    input.digest = Persistence::HashPreparedRegionDigest(*prepared);
                }
                regions.push_back(input);
            }
        }
        const auto runtime = CaptureRuntimeHashes(want_composite, want_sub, requested, work);
        return Persistence::CaptureAuthorityHashes(
            state, cursor, projection, entity_snapshot_json, runtime, parts, requested, work);
    } catch (const std::exception& error) {
        LatchRegionFault(m_worldClock.tick(), error.what());
        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
    }
}

std::optional<std::uint64_t>
GameSession::CaptureSessionDigest(Persistence::AuthorityHashWork* work) {
    // Same refusals, same owner-thread preflight and same regional projection as
    // CaptureAuthorityHashes(Composite); only the folding differs. Keep the two in step.
    if (!m_worldSystem || !m_waterSystem) {
        return std::nullopt;
    }
    if (!m_worldUsable || !IsSimulationTickBoundary()) {
        return std::nullopt;
    }
    try {
        m_worldSystem->quiesce_streaming_jobs_for_save();
        const auto cursor = m_worldSystem->CheckedWaterSimWindowCursor(m_waterSystem.get());
        if (!cursor) {
            return std::nullopt;
        }
        WorldStreamingState state;
        for (const auto& chunk : m_worldSystem->snapshot_streamed_chunks()) {
            if (chunk && chunk->has_simulation_authority() &&
                chunk->get_state() == ChunkState::Loading) {
                return std::nullopt;
            }
            state.insert_chunk(chunk);
        }
        std::optional<Persistence::SessionRegionDigests> projection;
        if (m_activeRegionsEnabled) {
            const auto keys = m_worldSystem->authority_region_keys();
            const auto directory =
                m_regionDurableDirectory.empty() ? GetWorldSaveDir() : m_regionDurableDirectory;
            std::optional<Persistence::RegionDigestOperation> operation;
            RunWorkerBoundary(m_jobSystem, "authority-digest-open", [&] {
                operation.emplace(directory, m_regionRequiresIndex);
            });
            auto& regions = projection.emplace();
            regions.reserve(keys.size());
            for (const auto& [rx, rz] : keys) {
                const RegionKey key{rx, rz};
                Persistence::SessionRegionDigest input{key, false, 0};
                if (const auto stamp = FrozenAuthority::Stamp(m_activeRegionLedger, key)) {
                    input.frozen = true;
                    input.digest = *stamp;
                } else {
                    auto inputs = m_worldSystem->region_digest_inputs(rx, rz);
                    inputs.require_index = m_regionRequiresIndex;
                    for (const auto& parked : inputs.parked) {
                        if (parked && parked->has_simulation_authority() &&
                            parked->get_state() == ChunkState::Loading) {
                            return std::nullopt;
                        }
                    }
                    std::optional<Persistence::PreparedRegionDigest> prepared;
                    RunWorkerBoundary(m_jobSystem, "authority-digest-prepare", [&] {
                        if (operation) {
                            prepared = operation->prepare(key, inputs);
                        }
                    });
                    if (!prepared.has_value()) {
                        return std::nullopt;
                    }
                    input.digest = Persistence::HashPreparedRegionSessionDigest(*prepared, work);
                }
                regions.push_back(input);
            }
        }
        const auto runtime =
            CaptureRuntimeHashes(true, false, Persistence::AuthoritySubHashMask::All, work);
        return Persistence::ComputeSessionDigest(state, *cursor, projection, runtime, work);
    } catch (const std::exception& error) {
        LatchRegionFault(m_worldClock.tick(), error.what());
        return std::nullopt;
    }
}

Persistence::AuthorityCaptureResult
GameSession::CaptureAuthorityHashes(const std::string& entity_snapshot_json,
                                    Persistence::AuthorityCaptureParts parts) {
    return CaptureAuthorityHashes(
        entity_snapshot_json, parts, Persistence::AuthoritySubHashMask::All);
}

Persistence::AuthorityCaptureResult
GameSession::CaptureAuthorityHashes(const std::string& entity_snapshot_json) {
    return CaptureAuthorityHashes(entity_snapshot_json, Persistence::AuthorityCaptureParts::All);
}

Persistence::AuthorityRuntimeHashes
GameSession::CaptureRuntimeHashes(bool want_composite,
                                  bool want_sub,
                                  Persistence::AuthoritySubHashMask requested,
                                  Persistence::AuthorityHashWork* work) {
    using Persistence::AuthoritySubHashMask;
    const auto want_runtime = [&](AuthoritySubHashMask slot) {
        return want_composite || (want_sub && Persistence::RequestsSubHash(requested, slot));
    };
    // A composite uses the same sorted pending deposits in both slots.
    // Narrow requests still avoid all unrelated authority projections.
    const auto authority =
        want_composite ? AuthorityHashState::Capture(*this) : AuthorityHashState{};
    Persistence::AuthorityRuntimeHashes runtime;
    const auto record_runtime = [&] {
        if (work) {
            ++work->runtime_hashes;
        }
    };
    if (want_runtime(AuthoritySubHashMask::Wind) && m_windFieldSystem) {
        runtime.wind = m_windFieldSystem->ComputeWindSubHash();
        record_runtime();
    }
    if (want_runtime(AuthoritySubHashMask::Weather) && m_weatherSystem) {
        runtime.weather = m_weatherSystem->ComputeWeatherSubHash();
        record_runtime();
    }
    if (want_runtime(AuthoritySubHashMask::Aether) ||
        (want_sub && Persistence::RequestsSubHash(requested, AuthoritySubHashMask::AetherState))) {
        runtime.aether_state =
            want_composite && m_activeRegionsEnabled && m_energyFieldState
                ? AuthorityHashState::EnergyHash(*m_energyFieldState, authority.pending_deposits)
                : ComputeAetherStateSubHash();
        record_runtime();
    }
    if (want_runtime(AuthoritySubHashMask::Aether)) {
        std::string aether;
        if (m_aetherFieldSystem) {
            aether = m_aetherFieldSystem->ComputeAetherSubHash();
            record_runtime();
        }
        runtime.aether =
            runtime.aether_state.empty()
                ? aether
                : Persistence::StableChecksum(aether + "|state:" + runtime.aether_state);
    }
    if (want_composite) {
        runtime.scent = ComputeScentSubHash();
        runtime.ecology = authority.FoldEcology(luminumbra::ai::ComputeEcologySubHash(m_registry));
        runtime.plant = ComputePlantSubHash();
        runtime.containers = Containers::CanonicalContainerState(m_registry);
        if (const auto carried = CarriedItems(); !carried.empty()) {
            runtime.ecology = Persistence::StableChecksum(runtime.ecology + "|carried:" + carried);
        }
        runtime.trace_fields = Persistence::SerializeTraceField(m_traceField);
        if (!m_registry.view<const Components::DestructibleComponent>().empty())
            runtime.destruction = std::to_string(m_destruction.state_hash(m_registry, 0));
        std::string error;
        if (!RegisteredComponents().Encode(
                m_registry, ComponentScope::Required, runtime.components, error))
            throw std::runtime_error("Authority capture refused: " + error);
    }
    return runtime;
}

std::string GameSession::FoldClockIntoEcologyHash(const std::string& ecology_hash) const {
    return AuthorityHashState::Capture(*this).FoldEcology(ecology_hash);
}

GroundNotifications GameSession::CaptureGroundNotifications() const {
    GroundNotifications notifications;
    if (m_activeRegionsEnabled) {
        notifications.next_sequence = m_simulationEventBus.next_sequence();
        if (m_simulationEventBus.pending_bytes("ground.spawned") == 0 &&
            m_simulationEventBus.pending_bytes("ground.despawned") == 0)
            return notifications;
        for (const auto& event : m_simulationEventBus.pending_events()) {
            if (luminumbra::simulation::IsGroundNotification(event.topic))
                notifications.events.push_back(event);
        }
    }
    return notifications;
}

void GameSession::RestoreWorldClock(const WorldClock& clock) {
    m_worldClock = clock;
    m_simulationClock.reset(clock.tick());
    if (RegionalWaterEnabled() && m_waterSystem) {
        m_waterSystem->ResetRegionalTimeline();
    }
    if (m_energyFieldState)
        m_energyFieldState->ResetEmptyAtTick(clock.tick());
    RestoreAmbientFieldsAtTick(clock.tick());
}

void GameSession::RestoreAmbientFieldsAtTick(std::uint64_t tick) {
    m_scentRecenterPending = false;
    RestoreRegionalScent();
    BindRegionalFieldQueries();
    if (m_regionalFieldsBound)
        ProjectRegionalWeather(tick, true);
    if (m_weatherSystem && m_windFieldSystem)
        m_weatherSystem->RestoreAtTick(tick, m_ambientFieldAnchor, *m_windFieldSystem);
    if (m_aetherFieldSystem) {
        // Nonregional tick zero is the constructor's emission-only initial state.
        const bool initial_schedule = !m_activeRegionsEnabled && m_weatherSchedule && tick == 0;
        m_aetherFieldSystem->Update(
            tick, m_ambientFieldAnchor, initial_schedule ? nullptr : m_windFieldSystem.get());
    }
}

namespace {

bool CopyDurableRegionsForSave(const std::vector<IVec3>& inventory,
                               const WorldStreamingState& state,
                               const fs::path& source_dir,
                               const fs::path& save_dir) {
    // Transfer each source region once. Resident/parked truth supersedes disk;
    // memory and decode work are bounded by one admitted region at a time.
    Persistence::WorldSaveService copier;
    std::vector<std::string> copy_errors;
    std::map<std::pair<int, int>, std::unordered_set<ChunkID>> disk_regions;
    for (const auto& coords : inventory) {
        const auto id = Chunk::calculate_id(coords);
        if (state.find_chunk(id))
            continue;
        int rx = 0, rz = 0;
        Persistence::WorldSaveService::region_coords_for_chunk(coords, rx, rz);
        disk_regions[{rx, rz}].insert(id);
    }
    bool copied = true;
    for (const auto& [region, expected] : disk_regions) {
        std::vector<std::shared_ptr<Chunk>> chunks;
        const auto path = Persistence::WorldSaveService::region_file_path(
            source_dir, region.first, region.second);
        if (!Persistence::WorldSaveService::read_region_chunks(path, chunks, &copy_errors)) {
            copied = false;
            break;
        }
        WorldStreamingState transferred;
        for (const auto& chunk : chunks)
            if (expected.contains(chunk->get_id()))
                transferred.insert_chunk(chunk);
        if (transferred.size() != expected.size()) {
            copy_errors.push_back("expected durable chunk missing during save-as");
            copied = false;
            break;
        }
        if (!copier.save_world(transferred, save_dir, &copy_errors)) {
            copied = false;
            break;
        }
    }
    if (!copied) {
        return RefuseWorldSave("cannot copy durable regions", copy_errors);
    }
    return true;
}

// Every enabled or already indexed save uses one snapshot transaction: recovery, validation,
// then every indexed member writer joins it and the index is published once at Commit.
// Construction, publication and rollback must stay on the same writer thread.
class OuterSaveTransaction {
public:
    OuterSaveTransaction(const fs::path& save_dir,
                         std::uint64_t tick,
                         std::vector<std::array<float, 3>> anchors)
        : m_facts(save_dir)
        , m_transaction(
              save_dir, tick, std::move(anchors), &Persistence::WorldSaveService::member_digest)
        , m_save_dir(save_dir) {}

    // Recovers an interrupted save, validates the directory once, then opens the journal.
    bool Start() {
        std::vector<std::string> errors;
        if (Persistence::recover_pending_journal(m_save_dir, &errors) ==
            Persistence::RecoveryOutcome::Failed)
            return RefuseWorldSave("journal recovery failed", errors);
        if (!m_facts.validate(&errors))
            return RefuseWorldSave("invalid destination snapshot", errors);
        if (!m_transaction.begin(&errors))
            return RefuseWorldSave("cannot begin snapshot transaction", errors);
        return true;
    }

    bool Commit() {
        std::vector<std::string> errors;
        if (!Persistence::WorldSaveService::finalize_indexed_envelope(m_save_dir, &errors) ||
            !m_transaction.commit(&errors)) {
            return RefuseWorldSave("cannot commit snapshot transaction", errors);
        }
        m_facts.run_deferred();
        return true;
    }

private:
    // Declared in this order so the transaction (which rolls back) is destroyed before the facts.
    Persistence::WorldSaveService::SaveFactsScope m_facts;
    Persistence::SaveTransaction m_transaction;
    fs::path m_save_dir;
};

std::unique_ptr<OuterSaveTransaction>
StartOuterSave(const fs::path& save_dir, std::uint64_t tick, const std::optional<Vec3>& anchor) {
    std::vector<std::array<float, 3>> anchors;
    if (anchor)
        anchors.push_back({anchor->x, anchor->y, anchor->z});
    auto outer = std::make_unique<OuterSaveTransaction>(save_dir, tick, std::move(anchors));
    if (!outer->Start())
        return nullptr;
    return outer;
}

} // namespace

bool GameSession::EnableFarWorldAuthorityProducer(const World::FarWorldAuthorityConfig& config,
                                                  std::string& error) {
    error.clear();
    if (!m_worldUsable || !m_worldSystem || FarWorldSourceDirectory().empty() ||
        !IsSimulationTickBoundary()) {
        error = "Source capture requires a saved world at an owner boundary.";
        return false;
    }
    if (m_worldSystem->pending_publication_chunks() != 0 ||
        !m_worldSystem->get_streaming_telemetry_stats().quiescent()) {
        error = "Source capture attachment requires settled streaming publication.";
        return false;
    }
    if (m_farWorldBindingEpoch == std::numeric_limits<std::uint64_t>::max()) {
        error = "Source capture binding epoch exhausted.";
        return false;
    }
    try {
        if (!config.source.memory) {
            error = "Source capture requires a memory domain.";
            return false;
        }
        World::FarVolumeMemoryLease control(*config.source.memory);
        if (!control.TryCharge(sizeof(World::FarWorldAuthorityProducer))) {
            error = "Source capture control admission refused.";
            return false;
        }
        auto candidate = std::allocate_shared<World::FarWorldAuthorityProducer>(
            World::FarVolumePoolAllocator<World::FarWorldAuthorityProducer>(config.source.memory),
            config.source,
            std::move(control));
        if (!candidate->configure_capture(config.capture)) {
            error = "Source capture requires finite limits.";
            return false;
        }
        m_worldSystem->quiesce_streaming_jobs_for_save();
        bool admitted = false;
        RunWorkerBoundary(m_jobSystem, "far-source-admit", [&] {
            admitted = candidate->admit_saved_source(
                FarWorldSourceDirectory(), config.capture.read, error);
        });
        if (!admitted) {
            return false;
        }
        if (!m_worldSystem->set_far_world_authority_changes(candidate->changes())) {
            error = "Source capture membership exceeds its limit.";
            return false;
        }
        // Membership attachment is transactional. Retire the previous epoch only
        // after every candidate admission succeeds, before releasing its owner.
        if (m_farWorldAuthorityProducer)
            m_farWorldAuthorityProducer->retire();
        m_farWorldAuthorityProducer = std::move(candidate);
        ++m_farWorldBindingEpoch;
        m_farWorldSourceNeedsRefresh = false;
        return true;
    } catch (const std::bad_alloc&) {
        error = "Source capture allocation refused.";
        return false;
    } catch (const std::runtime_error& failure) {
        error = failure.what();
        return false;
    }
}
World::FarWorldAuthorityProducer* GameSession::GetFarWorldAuthorityProducer() {
    return m_farWorldAuthorityProducer.get();
}
bool GameSession::FarCaptureBinding::current() const {
    return producer && world && epoch != 0 && !producer->retired();
}
GameSession::FarCaptureBinding GameSession::AcquireFarWorldCaptureBinding() const {
    if (!m_worldUsable || !m_worldSystem || !m_farWorldAuthorityProducer ||
        !IsSimulationTickBoundary()) {
        return {};
    }
    return {m_farWorldAuthorityProducer, m_worldSystem, m_worldRevision, m_farWorldBindingEpoch};
}
bool GameSession::PumpFarWorldAuthorityCapture(bool prepare_only, bool* stream_wait_requested) {
    if (!m_farWorldAuthorityProducer || !m_worldUsable || !IsSimulationTickBoundary()) {
        return false;
    }
    if (m_farWorldAuthorityProducer->capture_status().paused) {
        if (!prepare_only)
            m_farWorldAuthorityProducer->pump_capture();
        return false;
    }
    if (m_farWorldSourceNeedsRefresh) {
        if (Persistence::SaveTransaction::active_for(GetWorldSaveDir())) {
            const bool paused = m_farWorldAuthorityProducer->capture_status().paused;
            FenceFarWorldAuthorityReads(true);
            if (!prepare_only)
                m_farWorldAuthorityProducer->pump_capture();
            FenceFarWorldAuthorityReads(paused);
            return false;
        }
        std::string error;
        bool refreshed = false;
        try {
            RunWorkerBoundary(m_jobSystem, "far-source-refresh", [&] {
                refreshed = m_farWorldAuthorityProducer->refresh_saved_source(
                    FarWorldSourceDirectory(), error);
            });
        } catch (const std::exception& failure) {
            LUMINUMBRA_CORE_ERROR("Source refresh refused: {}", failure.what());
            return false;
        }
        if (!refreshed) {
            return false;
        }
        m_farWorldSourceNeedsRefresh = false;
    }
    if (prepare_only && stream_wait_requested) {
        *stream_wait_requested = m_farWorldAuthorityProducer->needs_capture_boundary();
        return true;
    }
    if (m_farWorldAuthorityProducer->needs_capture_boundary()) {
        m_worldSystem->quiesce_streaming_jobs_for_save();
    }
    if (prepare_only)
        return true;
    if (m_farWorldAuthorityProducer->capture_status().active) {
        // Only an active capture reads committed bytes. Keep idle pumps and
        // published-memory capture on the owner without per-frame job allocation.
        bool pump_started = false;
        try {
            RunWorkerBoundary(m_jobSystem, "far-source-capture", [&] {
                pump_started = true;
                m_farWorldAuthorityProducer->pump_capture();
            });
        } catch (const std::exception& failure) {
            if (!pump_started) {
                struct ResumeSourceReads {
                    World::FarWorldAuthorityProducer& producer;
                    ~ResumeSourceReads() {
                        producer.fence_source_reads(false);
                    }
                };
                // The paused branch above already returned. Advance the existing
                // deadline on admission failure with committed reads fenced.
                FenceFarWorldAuthorityReads(true);
                const ResumeSourceReads resume{*m_farWorldAuthorityProducer};
                m_farWorldAuthorityProducer->pump_capture();
            }
            LUMINUMBRA_CORE_ERROR("Source read refused: {}", failure.what());
        }
    } else {
        m_farWorldAuthorityProducer->pump_capture();
    }
    return true;
}
void GameSession::FenceFarWorldAuthorityReads(bool paused) {
    if (m_farWorldAuthorityProducer) {
        m_farWorldAuthorityProducer->fence_source_reads(paused);
    }
}
void GameSession::DisableFarWorldAuthorityProducer() {
    m_farWorldSourceNeedsRefresh = false;
    if (m_farWorldAuthorityProducer) {
        // Cancel retained sampling before membership detach can publish work or
        // any world service can be destroyed. External owners remain retired.
        m_farWorldAuthorityProducer->retire();
        if (m_worldSystem) {
            m_worldSystem->set_far_world_authority_changes({});
        }
        m_farWorldAuthorityProducer.reset();
    }
}

bool GameSession::SaveWorld() {
    DrainAutosave();
    if (m_transientWorld || m_metadata.worldId.empty())
        return RefuseWorldSave("no persistent world is open");
    return SaveWorldStateToImpl(GetWorldSaveDir(), nullptr, false, true);
}

bool GameSession::ReconcileWorldStateMetadataTo(const fs::path& save_dir,
                                                const std::string* owner_bytes) {
    if (m_activeRegionsEnabled || m_renderCalendar.has_value() || m_weatherSchedule)
        return SaveWorldMetadataTo(save_dir, nullptr, owner_bytes);
    std::string bytes;
    if (!PrepareWorldMetadataTo(save_dir, false, bytes, owner_bytes))
        return false;
    if (bytes.empty())
        return true;
    if (const char* error = Persistence::PublicationFilesystem::SaveVolumeError(save_dir)) {
        LUMINUMBRA_CORE_ERROR("{}", error);
        return false;
    }
    // This session operation may create a new metadata-only destination.
    std::error_code directory_error;
    Persistence::PublicationFilesystem::create_directories(save_dir, directory_error);
    if (directory_error)
        return RefuseWorldSave(directory_error.message());
    return Persistence::WorldSaveService::save_metadata(bytes, save_dir);
}

bool GameSession::SavedPresetCompatible(const std::filesystem::path& save_dir,
                                        const std::string& canonical) {
    if (!Persistence::SavedInputLimits::JsonDepthAllowed(canonical))
        return false;
    try {
        const auto preset_path = save_dir / "preset.json";
        nlohmann::json preset;
        bool preset_missing = false;
        if (!Persistence::ReadSavedJson(preset_path,
                                        Persistence::SavedInputLimits::kPresetBytes,
                                        preset,
                                        preset_missing,
                                        false))
            return false;
        const bool has_preset = !preset_missing;
        const auto metadata_path = save_dir / "world_info.json";
        nlohmann::json metadata;
        bool missing = false;
        if (!Persistence::ReadSavedJson(
                metadata_path, Persistence::SavedInputLimits::kMetadataBytes, metadata, missing) ||
            (!missing && !Persistence::AdmitMetadata(metadata)))
            return false;
        if (!missing) {
            if (!metadata.is_object())
                return false;
            if (metadata.contains("presetFormat") &&
                (!metadata.at("presetFormat").is_number_integer() ||
                 metadata.at("presetFormat") != Persistence::kSavedPresetFormat || !has_preset ||
                 !metadata.contains("presetIdentity")))
                return false;
            if (metadata.contains("presetIdentity") &&
                (canonical.empty() || !metadata.at("presetIdentity").is_string() ||
                 metadata.at("presetIdentity").get<std::string>() !=
                     Persistence::StableChecksum(canonical)))
                return false;
        }
        if (has_preset)
            return !canonical.empty() && preset.dump() == canonical;
        // A new preset needs one byte for its write-time newline. Existing
        // admitted presets above take the comparison path and need no replacement.
        return canonical.size() < Persistence::SavedInputLimits::kPresetBytes;
    } catch (const std::exception&) {
        return false;
    }
}

bool GameSession::SavedPresetCompatible(const std::filesystem::path& save_dir) const {
    return SavedPresetCompatible(save_dir, m_savedPresetJson);
}

namespace {
// What this session may claim about the terrain meshes in its saves. A world created by
// this build is current. A loaded world keeps the revision it was opened with: partial
// saves leave older chunk records in place, so only a rewrite of every record could
// raise it. A revision from a newer build is lowered to this build's own.
std::uint32_t SavedTerrainMesherRevision(const WorldMetadata& metadata) {
    return std::min(metadata.terrainMesherRevision, World::MarchingCubes::kTerrainMesherRevision);
}

bool PersistSavedPreset(const fs::path& save_dir,
                        const std::string& canonical,
                        Persistence::CreatedWorldArtifacts* artifacts = nullptr) {
    if (canonical.empty())
        return RefuseWorldSave("missing world preset");
    try {
        const auto path = save_dir / "preset.json";
        nlohmann::json preset;
        bool missing = false;
        if (!Persistence::ReadSavedJson(
                path, Persistence::SavedInputLimits::kPresetBytes, preset, missing, false))
            return RefuseWorldSave("cannot read the destination preset");
        if (!missing)
            return preset.dump() == canonical || RefuseWorldSave("destination preset changed");
        if (canonical.size() >= Persistence::SavedInputLimits::kPresetBytes ||
            !Persistence::SavedInputLimits::JsonDepthAllowed(canonical))
            return RefuseWorldSave("world preset exceeds saved input limits");
        return Persistence::WorldSaveService::write_file_durably(
            path, canonical + "\n", nullptr, artifacts);
    } catch (const std::exception& error) {
        return RefuseWorldSave(error.what());
    }
}
} // namespace

bool GameSession::SaveWorldMetadataTo(const fs::path& save_dir,
                                      Persistence::CreatedWorldArtifacts* artifacts,
                                      const std::string* owner_bytes,
                                      const std::string& initial_components) const {
    if (!m_worldUsable || save_dir.empty())
        return RefuseWorldSave("world or metadata destination unavailable");
    if (!HandsSettled())
        return RefuseWorldSave("item transfers are still pending");
    if (FoliageStep::PersistencePending(*this))
        return RefuseWorldSave("foliage updates are still pending");
    if (!IsSimulationTickBoundary())
        return RefuseWorldSave("simulation tick in progress");
    if ((m_transientWorld || m_metadata.worldId.empty()) &&
        (m_activeRegionsEnabled || !m_renderCalendar))
        return RefuseWorldSave("metadata requires a persistent world");
    if (const char* error = Persistence::PublicationFilesystem::SaveVolumeError(save_dir)) {
        LUMINUMBRA_CORE_ERROR("{}", error);
        return false;
    }
    if (!ClockConfigurationCompatible(save_dir, m_activeRegionsEnabled))
        return false;
    if (!SavedPresetCompatible(save_dir))
        return RefuseWorldSave("incompatible destination preset or identity");
    std::string bytes;
    if (!PrepareWorldMetadataTo(save_dir, true, bytes, owner_bytes))
        return false;
    std::vector<std::string> errors;
    if (!Persistence::WorldSaveService::validate_save(save_dir, &errors))
        return RefuseWorldSave("invalid destination snapshot", errors);
    std::error_code directory_error;
    Persistence::PublicationFilesystem::create_directories(save_dir, directory_error);
    if (directory_error)
        return RefuseWorldSave(directory_error.message());
    GroundObjectStore ground;
    if (!PersistSavedPreset(save_dir, m_savedPresetJson, artifacts)) {
        return false;
    }
    if (m_activeRegionsEnabled) {
        const auto notifications = CaptureGroundNotifications();
        if (!GroundObjectsToSave(ground, notifications))
            return false;
        return Persistence::WorldSaveService::save_metadata_active_regions_and_ground_objects(
            bytes,
            m_activeRegionLedger,
            ground,
            notifications,
            save_dir,
            nullptr,
            artifacts,
            initial_components);
    }
    if (!GroundObjectsToSave(ground, {}))
        return false;
    return Persistence::WorldSaveService::save_metadata(
        bytes, save_dir, nullptr, artifacts, initial_components);
}

// Destination identity, extensions and recovery are resolved by the writer. Only
// the inputs that depend on live simulation state are captured at the boundary.
void GameSession::SetSessionRecord(std::function<std::string()> record) {
    m_sessionRecord = std::move(record);
}

struct GameSession::SaveMetadata {
    WorldMetadata m_metadata;
    std::uint32_t m_numericSeed = 0;
    bool m_activeRegionsEnabled = false;
    bool m_transientWorld = false;
    std::string m_savedPresetJson;
    std::optional<WorldCalendar> m_renderCalendar;
    std::shared_ptr<const Systems::WeatherSchedule> m_weatherSchedule;
    WorldClock m_worldClock;
    Vec3 m_ambientFieldAnchor{};
    Vec3 weather_anchor{};
    Vec3 spawn{};
    bool write_spawn = false;
    std::uint64_t tick = 0;
    std::optional<std::size_t> cursor;
    std::optional<int> farming_seeds;
    nlohmann::json destructibles = nlohmann::json::object();
    std::string session_record;
    std::string session_inventory;

    bool Capture(const GameSession& session, const std::string* owner_bytes);
    bool PrepareWorldMetadataTo(const fs::path& save_dir,
                                bool full_metadata,
                                std::string& bytes,
                                const std::string* owner_bytes) const;
};

bool GameSession::SaveMetadata::Capture(const GameSession& session,
                                        const std::string* owner_bytes) {
    if (!session.HandsSettled()) {
        return RefuseWorldSave("item transfers are still pending");
    }
    m_metadata = session.m_metadata;
    if (session.m_hadFarmingInventory ||
        (session.m_items && !session.m_continuationOptions.owner_continuation)) {
        const auto& context = session.m_registry.ctx();
        farming_seeds = context.get<luminumbra::foliage::FarmingController>().seeds;
        if (*farming_seeds < 0)
            return RefuseWorldSave("invalid farming seed inventory");
    }
    m_numericSeed = session.m_numericSeed;
    m_activeRegionsEnabled = session.m_activeRegionsEnabled;
    m_transientWorld = session.m_transientWorld;
    m_savedPresetJson = session.m_savedPresetJson;
    m_renderCalendar = session.m_renderCalendar;
    m_weatherSchedule = session.m_weatherSchedule;
    m_worldClock = session.m_worldClock;
    m_ambientFieldAnchor = session.m_ambientFieldAnchor;
    if (m_weatherSchedule)
        weather_anchor = session.m_weatherSystem->ScheduleAnchor();
    tick = session.GetSimulationTickCount();
    cursor = session.m_worldSystem
                 ? session.m_worldSystem->CheckedWaterSimWindowCursor(session.m_waterSystem.get())
                 : std::nullopt;
    if (!cursor) {
        return RefuseWorldSave("water scheduler is detached or replaced");
    }
    if (owner_bytes && session.m_sessionRecord) {
        session_record = session.m_sessionRecord();
        if (session_record.empty()) {
            return RefuseWorldSave("cannot encode session membership");
        }
    }
    if (session.m_sessionPlayers && session.m_sessionPlayers->actions().HasItems()) {
        if (!owner_bytes) {
            return RefuseWorldSave("session inventory requires an owner continuation");
        }
        SessionRecord inventory;
        session.m_sessionPlayers->Save(inventory);
        session_inventory = EncodeSessionInventory(inventory);
        if (session_inventory.empty()) {
            return RefuseWorldSave("cannot encode session inventory");
        }
    }
    spawn = session.m_metadata.spawnPoint;
    const auto& plan = session.m_continuationOptions.body_plan;
    write_spawn = plan && plan->player.valid() && !owner_bytes && !session.m_bodyRoster.empty();
    if (write_spawn && plan && !plan->noclip) {
        const auto* player = session.m_bodyRoster.Find(plan->player);
        if (!player)
            return RefuseWorldSave("player body missing from spawn snapshot");
        spawn = World::ProjectBodyAvatar(0, player->ledger.state()).position;
        spawn.y += 1.8f * 0.95f;
    }
    if (!Persistence::write_destructibles(
            destructibles, session.m_registry, session.m_destruction.fracture_library()))
        return RefuseWorldSave("cannot encode destructibles");
    return true;
}

bool GameSession::PrepareWorldMetadataTo(const fs::path& save_dir,
                                         bool full_metadata,
                                         std::string& bytes,
                                         const std::string* owner_bytes) const {
    SaveMetadata metadata;
    return metadata.Capture(*this, owner_bytes) &&
           metadata.PrepareWorldMetadataTo(save_dir, full_metadata, bytes, owner_bytes);
}

bool GameSession::SaveMetadata::PrepareWorldMetadataTo(const fs::path& save_dir,
                                                       bool full_metadata,
                                                       std::string& bytes,
                                                       const std::string* owner_bytes) const {
    if (!cursor)
        return RefuseWorldSave("missing water simulation cursor");
    // Regions-off saves have no regional clock. Without a weather schedule they
    // record the tick their wind, weather and Aether fields had reached, so a
    // reload can re-derive them. Owner saves carry their own continuation.
    const auto set_legacy_ambient_tick = [this](nlohmann::json& metadata, bool owner_save) {
        metadata.erase("legacyAmbientTick");
        if (!m_activeRegionsEnabled && !m_weatherSchedule && !owner_save && tick != 0)
            metadata["legacyAmbientTick"] = tick;
    };
    nlohmann::json owner_metadata;
    bool owner_metadata_missing = true;
    // An empty destination selects detached checkpoint encoding. It has no
    // previous generation or destination metadata to reconcile.
    const bool detached = save_dir.empty() && owner_bytes && full_metadata;
    if (owner_bytes && !detached) {
        // Admit the destination before choosing a metadata writer. A transient
        // calendar also takes the full-writer path, but must retain destination
        // identity and extensions and budget the combined document before writes.
        if (!Persistence::ReadSavedJson(save_dir / "world_info.json",
                                        Persistence::SavedInputLimits::kMetadataBytes,
                                        owner_metadata,
                                        owner_metadata_missing) ||
            (!owner_metadata_missing &&
             (!owner_metadata.is_object() || !Persistence::AdmitMetadata(owner_metadata) ||
              !ValidateWorldSeedMetadata(owner_metadata).empty() ||
              !ValidateTerrainMesherRevisionMetadata(owner_metadata).empty() ||
              !ValidateRockKitMetadata(owner_metadata).empty()))) {
            return RefuseWorldSave("invalid destination world metadata");
        }
        if (!owner_metadata_missing && owner_metadata.contains("seed")) {
            const auto& seed_text = owner_metadata.at("seed").get_ref<const std::string&>();
            // Empty legacy seed text requests randomness; it cannot identify an
            // existing destination deterministically.
            if (seed_text.empty()) {
                return RefuseWorldSave("destination has no reproducible seed");
            }
            const auto seed = owner_metadata.contains("seedConversionVersion")
                                  ? owner_metadata.at("resolvedSeed").get<std::uint32_t>()
                                  : ResolveWorldSeed(seed_text, 0);
            if (seed != m_numericSeed) {
                return RefuseWorldSave("destination seed differs from this world");
            }
        }
    }
    if (!owner_bytes) {
        nlohmann::json existing;
        bool missing = false;
        if (!Persistence::ReadSavedJson(save_dir / "world_info.json",
                                        Persistence::SavedInputLimits::kMetadataBytes,
                                        existing,
                                        missing))
            return RefuseWorldSave("cannot read destination metadata");
        if (!missing && existing.contains("owner_continuation"))
            return RefuseWorldSave("cannot overwrite an exact owner save without its owners");
    }
    const bool transient_owners = owner_bytes && m_transientWorld && !detached;
    if ((!full_metadata && !m_activeRegionsEnabled && !m_renderCalendar && !m_weatherSchedule) ||
        transient_owners) {
        nlohmann::json metadata;
        bool missing = false;
        if (owner_bytes) {
            metadata = std::move(owner_metadata);
            missing = owner_metadata_missing;
        } else if (!Persistence::ReadSavedJson(save_dir / "world_info.json",
                                               Persistence::SavedInputLimits::kMetadataBytes,
                                               metadata,
                                               missing) ||
                   (!missing && (!metadata.is_object() || !Persistence::AdmitMetadata(metadata)))) {
            return RefuseWorldSave("invalid destination metadata");
        }
        if (missing && cursor.value() == 0 && !owner_bytes && !write_spawn &&
            destructibles.empty() && !farming_seeds) {
            bytes.clear();
            return true;
        }
        if (missing)
            metadata = {{"container_version", Persistence::WorldSaveService::kContainerVersion},
                        {"terrainGenerationRevision",
                         Persistence::WorldSaveService::kTerrainGenerationRevision},
                        {"authorityRulesRevision",
                         luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision}};
        metadata.erase("destructibles");
        if (!destructibles.empty())
            metadata.update(destructibles);
        metadata.erase("renderCalendar");
        if (transient_owners && m_renderCalendar) {
            metadata["renderCalendar"] = WorldClock(0, *m_renderCalendar).calendar_metadata();
        }
        // Partial writes preserve unrelated legacy metadata, but must not
        // reinstall a schedule removed by snapshot adoption.
        metadata.erase("weatherSchedule");
        metadata.erase("weatherScheduleTick");
        metadata.erase("weatherScheduleAnchor");
        if (metadata.contains("container_version") &&
            metadata.at("container_version") == Persistence::kScheduledWeatherMetadataVersion) {
            metadata["container_version"] =
                metadata.contains("snapshotFormat")
                    ? Persistence::WorldSaveService::kIndexedMetadataVersion
                    : Persistence::WorldSaveService::kContainerVersion;
        }
        metadata["waterSimCursor"] = cursor.value();
        if (farming_seeds)
            metadata["farmingInventory"] = {{"version", 1}, {"seeds", *farming_seeds}};
        if (write_spawn) {
            metadata["spawnPoint"] = {{"x", spawn.x}, {"y", spawn.y}, {"z", spawn.z}};
            metadata["presetIdentity"] = Persistence::StableChecksum(m_savedPresetJson);
        }
        set_legacy_ambient_tick(metadata, owner_bytes != nullptr);
        // A partial save never raises what the destination already records.
        if (const auto revision = std::min(SavedTerrainMesherRevision(m_metadata),
                                           ReadTerrainMesherRevision(metadata));
            revision != 0)
            metadata["terrainMesherRevision"] = revision;
        else
            metadata.erase("terrainMesherRevision");
        if (m_metadata.rockKit != 0)
            metadata["rockKit"] = RockKitText(m_metadata.rockKit);
        if (owner_bytes) {
            metadata["owner_continuation"] = *owner_bytes;
            // It names the owners of these avatars, so the two always change together.
            metadata.erase(kSessionInventoryKey);
            if (!session_inventory.empty()) {
                metadata[kSessionInventoryKey] = session_inventory;
            }
            metadata.erase(Persistence::kSessionPlayersKey);
            if (!session_record.empty())
                metadata[Persistence::kSessionPlayersKey] = session_record;
        }
        if (transient_owners && m_weatherSchedule) {
            metadata["container_version"] = Persistence::kScheduledWeatherMetadataVersion;
            metadata["weatherSchedule"] = m_weatherSchedule->canonical_bytes();
            metadata["weatherScheduleTick"] = tick;
            const auto& anchor = weather_anchor;
            metadata["weatherScheduleAnchor"] = {anchor.x, anchor.y, anchor.z};
        }
        if (!Persistence::BoundedJsonDump(
                metadata, Persistence::SavedInputLimits::kMetadataBytes, bytes, 4)) {
            LUMINUMBRA_CORE_ERROR(
                "Saved-input admission refused: metadata exceeds 2 MiB compatibility limit.");
            return false;
        }
        return Persistence::WorldSaveService::admit_metadata_bytes(bytes);
    }
    // Using nlohmann::json for robust saving
    nlohmann::json metadata_json = {
        {"container_version", Persistence::WorldSaveService::kContainerVersion},
        {"terrainGenerationRevision", Persistence::WorldSaveService::kTerrainGenerationRevision},
        {"authorityRulesRevision",
         luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision},
        {"presetFormat", Persistence::kSavedPresetFormat},
        {"presetIdentity", Persistence::StableChecksum(m_savedPresetJson)},
        {"name", m_metadata.name},
        {"seed", m_metadata.seed},
        {"worldType", m_metadata.worldType},
        {"creationTime", m_metadata.creationTime},
        {"spawnPoint", {{"x", spawn.x}, {"y", spawn.y}, {"z", spawn.z}}},
        // the rotating water sim-window cursor is evolution-relevant sim
        // state (which 64-chunk window sims first changes subsequent depths when more
        // chunks are awake than the per-tick cap). Persist it so a loaded session
        // resimulates the exact windows the original would. Saves that predate this
        // field load as 0 (the fresh-boot value).
        {"waterSimCursor", cursor.value()}};
    if (farming_seeds)
        metadata_json["farmingInventory"] = {{"version", 1}, {"seeds", *farming_seeds}};
    set_legacy_ambient_tick(metadata_json, owner_bytes != nullptr);

    if (m_metadata.seedConversionVersion != 0) {
        metadata_json["seedConversionVersion"] = m_metadata.seedConversionVersion;
        metadata_json["resolvedSeed"] = m_metadata.resolvedSeed;
    }
    if (const auto revision = SavedTerrainMesherRevision(m_metadata); revision != 0)
        metadata_json["terrainMesherRevision"] = revision;
    if (m_metadata.rockKit != 0)
        metadata_json["rockKit"] = RockKitText(m_metadata.rockKit);
    if (!m_activeRegionsEnabled && m_renderCalendar)
        metadata_json["renderCalendar"] = WorldClock(0, *m_renderCalendar).calendar_metadata();
    if (m_activeRegionsEnabled) {
        Persistence::WorldClockAuthority::WriteMetadata(m_worldClock, metadata_json);
        metadata_json["ambientFieldAnchor"] = {{"x", m_ambientFieldAnchor.x},
                                               {"y", m_ambientFieldAnchor.y},
                                               {"z", m_ambientFieldAnchor.z}};
    }
    // The indexed v2 roster is mandatory in both region modes, including creation.
    metadata_json["snapshotFormat"] = 1;
    metadata_json["container_version"] = Persistence::WorldSaveService::kIndexedMetadataVersion;
    if (m_weatherSchedule) {
        metadata_json["container_version"] = Persistence::kScheduledWeatherMetadataVersion;
        metadata_json["weatherSchedule"] = m_weatherSchedule->canonical_bytes();
        metadata_json["weatherScheduleTick"] = tick;
        const auto& anchor = weather_anchor;
        metadata_json["weatherScheduleAnchor"] = {anchor.x, anchor.y, anchor.z};
    }
    if (owner_bytes) {
        metadata_json["owner_continuation"] = *owner_bytes;
        if (!detached && !session_inventory.empty()) {
            metadata_json[kSessionInventoryKey] = session_inventory;
        }
        if (!detached && !session_record.empty())
            metadata_json[Persistence::kSessionPlayersKey] = session_record;
    }
    if (!destructibles.empty())
        metadata_json.update(destructibles);
    if (!Persistence::AdmitMetadata(metadata_json) ||
        !Persistence::BoundedJsonDump(
            metadata_json, Persistence::SavedInputLimits::kMetadataBytes, bytes, 4)) {
        LUMINUMBRA_CORE_ERROR("Saved-input admission refused: metadata compatibility limit.");
        return false;
    }
    return Persistence::WorldSaveService::admit_metadata_bytes(bytes);
}

std::filesystem::path GameSession::GetSaveRootPath() const {
    return m_saveRootPath.empty() ? RuntimeRoot(m_rootPath) : m_saveRootPath;
}

std::filesystem::path GameSession::GetWorldSaveDir() const {
    if (m_transientWorld || m_metadata.worldId.empty()) {
        return {};
    }
    return GetSaveRootPath() / "worlds/saves" / m_metadata.worldId;
}

namespace {

void ResetSaveWork(WorldStateSaveReport* report) {
    if (report) {
        report->work = {};
    }
}

bool AdmitSavePayloadRemoval(const fs::path& path) {
#if defined(_WIN32) && !defined(__CYGWIN__)
    // Probe deletion sharing explicitly, independently of recovery's read access.
    // Close before publication: a deleted-but-open file can reserve its name.
    const HANDLE handle = CreateFileW(path.c_str(),
                                      DELETE | FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr,
                                      OPEN_EXISTING,
                                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                      nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD failure = GetLastError();
        return failure == ERROR_FILE_NOT_FOUND || failure == ERROR_PATH_NOT_FOUND;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool admitted =
        GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info) &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
    const bool closed = CloseHandle(handle) != 0;
    return admitted && closed;
#else
    const Persistence::SavedInputFile input(path);
    Persistence::SavedInputFile::Version version{};
    return input.missing() || input.version(version);
#endif
}

struct SavePayloadRemovals {
    bool field_pages;
    bool energy;
    bool ground_objects;
    bool creatures;
    bool containers;
    bool trace_fields;
    bool explored_areas;
    bool discovered_places;
    bool components;
};

bool AdmitSavePayloadRemovals(const fs::path& directory, const SavePayloadRemovals& removals) {
    // Nine optional payloads; no world or directory traversal is added here.
    const auto members = std::to_array<std::pair<bool, fs::path>>({
        {removals.creatures, directory / luminumbra::ai::kCreaturePath},
        {removals.containers, directory / Containers::kContainerStatePath},
        {removals.trace_fields, directory / Persistence::kTraceFieldStatePath},
        {removals.explored_areas, directory / Persistence::kExploredAreaPath},
        {removals.discovered_places, directory / Persistence::kDiscoveredPlacesPath},
        {removals.components, directory / Persistence::kComponentStatePath},
        {removals.field_pages, Persistence::WorldSaveService::field_pages_path(directory)},
        {removals.energy, directory / "aether_state.efs"},
        {removals.ground_objects, Persistence::WorldSaveService::ground_objects_path(directory)},
    });
    for (const auto& [removing, path] : members) {
        if (removing && !AdmitSavePayloadRemoval(path)) {
            LUMINUMBRA_CORE_ERROR("World state save refused: cannot prepare payload removal: {}",
                                  Filesystem::GenericUtf8PathString(path));
            return false;
        }
    }
    return true;
}

struct PreparedSessionEnergy {
    std::optional<luminumbra::fields::EnergyFieldState> state;
    std::string bytes;
    bool remove = false;
};

bool PrepareSessionEnergy(const luminumbra::fields::EnergyFieldState* energy,
                          bool active_regions,
                          const ActiveRegionLedger& ledger,
                          std::uint64_t tick,
                          PreparedSessionEnergy& prepared) {
    if (!energy)
        return true;
    try {
        auto snapshot = *energy;
        // Serialize once into the energy writer's named record-byte bound.
        if (active_regions) {
            if (!snapshot.ValidateRegionalOwners(ledger.records(), ledger.energy_ages()))
                throw std::length_error("Regional energy owners or ages do not match ledger");
            prepared.bytes = snapshot.SerializeRegionalRecord();
            // Empty payloads omit EFS1, but a nondefault channel count must survive reopen.
            if (prepared.bytes.empty() && snapshot.channels() != 2)
                prepared.bytes = "EFS2 " + std::to_string(snapshot.channels()) + " 0\n";
            prepared.remove = prepared.bytes.empty();
        } else {
            if (snapshot.page_count() == 0) {
                const auto next_fire = snapshot.next_fire_tick();
                prepared.remove =
                    next_fire > tick && next_fire - tick == luminumbra::fields::kEnergyCadenceTicks;
            }
            prepared.bytes = snapshot.SerializeRecord(tick);
        }
        prepared.state = std::move(snapshot);
    } catch (const std::length_error& error) {
        LUMINUMBRA_CORE_ERROR("{}", error.what());
        return false;
    }
    return true;
}

// Publishes the save work performed between construction and destruction on this thread.
class SaveWorkScope {
public:
    explicit SaveWorkScope(WorldStateSaveReport* report)
        : m_report(report)
        , m_before(Persistence::WorldSaveService::work_counts()) {}
    SaveWorkScope(const SaveWorkScope&) = delete;
    SaveWorkScope& operator=(const SaveWorkScope&) = delete;
    SaveWorkScope(SaveWorkScope&&) = delete;
    SaveWorkScope& operator=(SaveWorkScope&&) = delete;
    ~SaveWorkScope() {
        if (m_report) {
            m_report->work = Persistence::WorldSaveService::work_counts() - m_before;
        }
    }

private:
    WorldStateSaveReport* m_report;
    Persistence::SaveWorkCounts m_before;
};

// Guards the creature member in the active save transaction when this save changes it.
bool ProtectCreatureMember(const fs::path& save_dir,
                           bool remove,
                           const std::string& bytes,
                           std::vector<std::string>* errors) {
    if (!remove && bytes.empty())
        return true;
    auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
    return transaction && transaction->protect({luminumbra::ai::kCreaturePath}, errors);
}

// Removes or rewrites the creature member; a save does at most one of the two.
bool PublishCreatureMember(const fs::path& save_dir,
                           bool remove,
                           const std::string& bytes,
                           std::vector<std::string>* errors) {
    if (remove)
        return Persistence::WorldSaveService::remove_member(
            save_dir, luminumbra::ai::kCreaturePath, errors);
    if (bytes.empty())
        return true;
    return Persistence::WorldSaveService::write_member_bytes(
        save_dir, luminumbra::ai::kCreaturePath, bytes, errors);
}

// Guards the container member in the active save transaction when this save changes it. A save
// outside any transaction (legacy single-region worlds) writes through its own scope instead.
bool ProtectContainerMember(const fs::path& save_dir,
                            bool remove,
                            const std::string& bytes,
                            std::vector<std::string>* errors) {
    if (!remove && bytes.empty())
        return true;
    auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
    return !transaction || transaction->protect({Containers::kContainerStatePath}, errors);
}

// Removes or rewrites the container member; a save does at most one of the two.
bool PublishContainerMember(const fs::path& save_dir,
                            bool remove,
                            const std::string& bytes,
                            std::vector<std::string>* errors) {
    if (remove)
        return Persistence::WorldSaveService::remove_member(
            save_dir, Containers::kContainerStatePath, errors);
    if (bytes.empty())
        return true;
    return Persistence::WorldSaveService::write_member_bytes(
        save_dir, Containers::kContainerStatePath, bytes, errors);
}

bool ProtectTraceFieldMember(const fs::path& save_dir,
                             bool remove,
                             const std::string& bytes,
                             std::vector<std::string>* errors) {
    if (!remove && bytes.empty())
        return true;
    auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
    return !transaction || transaction->protect({Persistence::kTraceFieldStatePath}, errors);
}

bool PublishTraceFieldMember(const fs::path& save_dir,
                             bool remove,
                             const std::string& bytes,
                             std::vector<std::string>* errors) {
    if (remove)
        return Persistence::WorldSaveService::remove_member(
            save_dir, Persistence::kTraceFieldStatePath, errors);
    if (bytes.empty())
        return true;
    return Persistence::WorldSaveService::write_member_bytes(
        save_dir, Persistence::kTraceFieldStatePath, bytes, errors);
}

bool ProtectExploredAreaMember(const fs::path& save_dir,
                               bool remove,
                               const std::string& bytes,
                               std::vector<std::string>* errors) {
    if (!remove && bytes.empty())
        return true;
    auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
    return !transaction || transaction->protect({Persistence::kExploredAreaPath}, errors);
}

bool PublishExploredAreaMember(const fs::path& save_dir,
                               bool remove,
                               const std::string& bytes,
                               std::vector<std::string>* errors) {
    if (remove)
        return Persistence::WorldSaveService::remove_member(
            save_dir, Persistence::kExploredAreaPath, errors);
    return bytes.empty() || Persistence::WorldSaveService::write_member_bytes(
                                save_dir, Persistence::kExploredAreaPath, bytes, errors);
}

bool ProtectDiscoveredPlacesMember(const fs::path& save_dir,
                                   bool remove,
                                   const std::string& bytes,
                                   std::vector<std::string>* errors) {
    if (!remove && bytes.empty())
        return true;
    auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
    return !transaction || transaction->protect({Persistence::kDiscoveredPlacesPath}, errors);
}

bool PublishDiscoveredPlacesMember(const fs::path& save_dir,
                                   bool remove,
                                   const std::string& bytes,
                                   std::vector<std::string>* errors) {
    if (remove)
        return Persistence::WorldSaveService::remove_member(
            save_dir, Persistence::kDiscoveredPlacesPath, errors);
    return bytes.empty() || Persistence::WorldSaveService::write_member_bytes(
                                save_dir, Persistence::kDiscoveredPlacesPath, bytes, errors);
}

bool ProtectComponentMember(const fs::path& save_dir,
                            bool remove,
                            const std::string& bytes,
                            std::vector<std::string>* errors) {
    if (!remove && bytes.empty())
        return true;
    auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
    return !transaction || transaction->protect({Persistence::kComponentStatePath}, errors);
}

bool PublishComponentMember(const fs::path& save_dir,
                            bool remove,
                            const std::string& bytes,
                            std::vector<std::string>* errors) {
    if (remove)
        return Persistence::WorldSaveService::remove_member(
            save_dir, Persistence::kComponentStatePath, errors);
    return bytes.empty() || Persistence::WorldSaveService::write_member_bytes(
                                save_dir, Persistence::kComponentStatePath, bytes, errors);
}

// A save must not overwrite or drop required state that this session cannot read.
bool ComponentsCompatible(const fs::path& save_dir, const ComponentRegistry& registry) {
    std::vector<ComponentBlock> saved;
    std::string error;
    if (Persistence::ReadComponentMember(save_dir, {}, saved, error) &&
        registry.Admit(saved, error))
        return true;
    LUMINUMBRA_CORE_ERROR("World save refused: {}", error);
    return false;
}

bool LoadTraceFieldMemberForSession(const fs::path& save_dir,
                                    const std::stop_token& stop,
                                    SimulatedTraceField& out,
                                    bool& input_refused,
                                    std::string& error) {
    out.clear();
    const Persistence::SavedInputFile input(save_dir / Persistence::kTraceFieldStatePath);
    if (input.missing())
        return true;
    input_refused = true;
    std::string bytes;
    if (!input.read(bytes, Persistence::kMaxTraceFieldBytes, stop)) {
        if (stop.stop_requested())
            return false;
        error = "Saved-input admission refused: unreadable trace field state.";
        return false;
    }
    std::string detail;
    if (!Persistence::ValidateTraceFieldMemberFraming(bytes, detail, &out)) {
        error = "Saved-input admission refused: " + detail;
        return false;
    }
    input_refused = false;
    return true;
}

// An empty capture lets the writer remove a stale pending member under save ownership.
bool CapturePendingMember(const luminumbra::simulation::OrderedEventBus& bus,
                          const luminumbra::fields::EnergyFieldState* energy,
                          std::string& pending_bytes) {
    try {
        const auto pending = Persistence::SimulationPendingState::capture(bus, energy);
        // Ground-only queues already have a complete durable representation.
        // Keep an exhausted or otherwise advanced cursor even with no deliveries.
        if (!pending.events.empty() || !pending.deposits.empty() ||
            (pending.next_sequence != 0 && bus.pending_count() == 0))
            pending_bytes = pending.encode();
    } catch (const std::exception& failure) {
        LUMINUMBRA_CORE_ERROR("Pending simulation save refused: {}", failure.what());
        return false;
    }
    return true;
}

// Guards, then removes or rewrites, the simulation-pending member when this save changes it.
bool PublishPendingMember(const fs::path& save_dir,
                          bool remove,
                          const std::string& bytes,
                          std::vector<std::string>* errors) {
    if (!remove && bytes.empty())
        return true;
    auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
    constexpr auto member = Persistence::SimulationPendingState::kMember;
    if (!transaction || !transaction->protect({member}, errors))
        return false;
    return remove
               ? Persistence::WorldSaveService::remove_member(save_dir, member, errors)
               : Persistence::WorldSaveService::write_member_bytes(save_dir, member, bytes, errors);
}

} // namespace

bool GameSession::SaveWorldState(WorldStateSaveReport* report) {
    DrainAutosave();
    ResetSaveWork(report);
    if (FoliageStep::PersistencePending(*this)) {
        return RefuseWorldSave("foliage updates are still pending");
    }
    if (report) {
        *report = {};
    }
    const fs::path save_dir = GetWorldSaveDir();
    if (save_dir.empty()) {
        return RefuseWorldSave("no persistent world is open");
    }
    return SaveWorldStateTo(save_dir, report);
}

bool GameSession::SaveWorldStateTo(const std::filesystem::path& save_dir,
                                   WorldStateSaveReport* report,
                                   bool full_snapshot) {
    return SaveWorldStateToImpl(
        save_dir, report, full_snapshot, m_activeRegionsEnabled || full_snapshot);
}

bool GameSession::PrepareCreatureSave(const Ecs::EntityRegistrySnapshot& plants,
                                      std::string& bytes) {
    try {
        SyncCreatureRegionsWhen(m_activeRegionsEnabled);
        if (m_activeRegionsEnabled && !m_creatureOwners.empty()) {
            const auto snapshot =
                luminumbra::ai::BuildCreatureSnapshot(m_registry, {.bodies = true});
            std::string error;
            if (!AdmitSessionCreatures(
                    snapshot, m_distantPolicy.get(), &m_activeRegionLedger, error) ||
                !luminumbra::ai::ValidateCreatureSnapshot(
                    snapshot, m_activeRegionLedger, m_groundObjects, plants, error)) {
                LUMINUMBRA_CORE_ERROR("World save refused: {}", error);
                return false;
            }
            bytes = luminumbra::ai::SerializeCreatureSnapshot(snapshot);
        }
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("Creature save refused: {}", error.what());
        return false;
    }
    return true;
}

bool GameSession::PrepareContainerSave(const Ecs::EntityRegistrySnapshot& plants,
                                       std::string& bytes) {
    if (!OwnedSerialsUnique()) {
        LUMINUMBRA_CORE_ERROR("World save refused: one item serial is held in two places.");
        return false;
    }
    try {
        const auto snapshot = Containers::BuildContainerSnapshot(m_registry);
        bytes = Containers::SerializeContainerSnapshot(snapshot);
        if (bytes.empty())
            return true;
        if (m_containerTables) {
            Containers::ContainerSnapshot checked;
            std::string error;
            if (!Containers::LoadContainerSnapshot(bytes,
                                                   m_containerTables->definitions,
                                                   m_containerTables->items,
                                                   checked,
                                                   error)) {
                LUMINUMBRA_CORE_ERROR("Container save refused: {}", error);
                return false;
            }
        }
        if (m_activeRegionsEnabled) {
            // The save must not publish identities its own load would refuse.
            const auto creatures =
                m_creatureOwners.empty()
                    ? luminumbra::ai::CreatureSnapshot{}
                    : luminumbra::ai::BuildCreatureSnapshot(m_registry, {.bodies = true});
            const std::string refusal = Persistence::ValidateContainerIdentities(
                snapshot, m_activeRegionLedger, m_groundObjects, plants, creatures);
            if (!refusal.empty()) {
                LUMINUMBRA_CORE_ERROR("Container save refused: {}", refusal);
                return false;
            }
        }
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("Container save refused: {}", error.what());
        return false;
    }
    return true;
}

bool GameSession::PrepareTraceFieldSave(std::string& bytes) const {
    try {
        bytes = Persistence::SerializeTraceField(m_traceField);
        if (bytes.empty())
            return true;
        std::string error;
        if (!Persistence::ValidateTraceFieldMemberFraming(bytes, error)) {
            LUMINUMBRA_CORE_ERROR("Trace field save refused: {}", error);
            return false;
        }
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("Trace field save refused: {}", error.what());
        return false;
    }
    return true;
}

void GameSession::ClearTraceObserverState() {
    m_traceMoverPrevious.clear();
    m_traceFireStates.clear();
    m_traceCaughtEntities.clear();
}

bool GameSession::RecordTraceStep(Vec3 at, Vec3 travel_dir, TraceActorKind actor) {
    return m_traceField.stamp_step(at, travel_dir, GetSimulationTickCount(), actor);
}

bool GameSession::RecordTraceBurn(Vec3 at, std::uint64_t duration_ticks) {
    return m_traceField.stamp_burn(at, GetSimulationTickCount(), duration_ticks);
}

bool GameSession::RecordTraceSpill(Vec3 at, Vec3 travel_dir, TraceActorKind actor) {
    return m_traceField.stamp_spill(at, GetSimulationTickCount(), travel_dir, actor);
}

void GameSession::ObserveSimulatedTraces(std::span<const std::pair<std::uint64_t, Vec3>> movers) {
    ObserveTraceEvents(GetSimulationTickCount(), movers);
}

void GameSession::ObserveTraceEvents(std::uint64_t tick,
                                     std::span<const std::pair<std::uint64_t, Vec3>> movers) {
    for (const auto& [mover_id, position] : movers) {
        const auto prior = m_traceMoverPrevious.find(mover_id);
        if (prior != m_traceMoverPrevious.end()) {
            const Vec3 delta = position - prior->second;
            const float distance = glm::length(glm::vec2(delta.x, delta.z));
            if (distance < 4.0f && (std::floor(position.x) != std::floor(prior->second.x) ||
                                    std::floor(position.z) != std::floor(prior->second.z))) {
                m_traceField.stamp_step(position, delta, tick, TraceActorKind::Player);
            }
        }
        m_traceMoverPrevious[mover_id] = position;
    }

    // Marks of one tick are sorted, so that the order of the registry cannot show in the field.
    using Mark = std::tuple<float, float, float, std::uint64_t>;
    std::vector<Mark> marks;
    std::map<std::uint64_t, std::uint8_t> current_fires; // only what burns now
    const auto fires =
        m_registry
            .view<const Components::TransformComponent, const Components::CombustibleComponent>();
    for (const auto entity : fires) {
        const auto key = static_cast<std::uint64_t>(entt::to_integral(entity));
        const auto& fuel = fires.get<const Components::CombustibleComponent>(entity);
        const auto state = fuel.state();
        const bool burning = state == Components::BurnState::Burning;
        const bool was_burning = m_traceFireStates.contains(key);
        if (burning) {
            current_fires.emplace(key, static_cast<std::uint8_t>(state));
        }
        if (burning == was_burning) {
            continue;
        }
        const Vec3 pos = fires.get<const Components::TransformComponent>(entity).position;
        if (burning) {
            marks.emplace_back(pos.x, pos.z, pos.y, fuel.burn_ticks_remaining);
        } else if (state == Components::BurnState::Burnt) {
            marks.emplace_back(pos.x, pos.z, pos.y, 0);
        }
    }
    // The longest burn of a cell comes last and decides when the ground grows back.
    std::sort(marks.begin(), marks.end(), [](const Mark& a, const Mark& b) {
        return std::tuple(std::get<3>(a), a) < std::tuple(std::get<3>(b), b);
    });
    for (const auto& [x, z, y, duration] : marks) {
        m_traceField.stamp_burn(Vec3{x, y, z}, tick, duration);
    }
    marks.clear();
    m_traceFireStates = std::move(current_fires);

    std::set<std::uint64_t> caught_now;
    const auto creatures =
        m_registry
            .view<const Components::TransformComponent, const Components::CreatureComponent>();
    for (const auto entity : creatures) {
        if (!creatures.get<const Components::CreatureComponent>(entity).eaten) {
            continue;
        }
        const auto key = static_cast<std::uint64_t>(entt::to_integral(entity));
        caught_now.insert(key);
        if (!m_traceCaughtEntities.contains(key)) {
            const Vec3 pos = creatures.get<const Components::TransformComponent>(entity).position;
            marks.emplace_back(pos.x, pos.z, pos.y, 0);
        }
    }
    std::sort(marks.begin(), marks.end());
    for (const auto& [x, z, y, unused] : marks) {
        m_traceField.stamp_spill(Vec3{x, y, z}, tick, Vec3{0.0f}, TraceActorKind::Blood);
    }
    m_traceCaughtEntities = std::move(caught_now);
}

void GameSession::AdvanceSimulatedTraces(std::uint64_t tick) {
    if (!m_traceField.empty()) {
        (void)m_traceField.advance(tick);
    }
    if (m_simulatedTracesEnabled) {
        TraceWalkers::Record(m_traceField, m_bodyRoster, m_registry, tick);
        ObserveTraceEvents(tick, {});
    }
}

namespace {

// Only indexed saves can bind a tile to a committed generation; others have nothing to publish.
// The outer scope includes disk-only edits brought across by a save-as.
bool PublishFarEdits(const std::filesystem::path& save_dir,
                     const Systems::SHIELD_WorldSystem& world,
                     std::vector<std::string>& errors) {
    if (!Persistence::SaveTransaction::active_for(save_dir)) {
        return true;
    }
    const auto* facts = Persistence::WorldSaveService::SaveFactsScope::active_for(save_dir);
    return facts && facts->far_edits().publish(save_dir, world, errors);
}

bool ProtectEntityMembers(const std::filesystem::path& save_dir,
                          bool remove_creatures,
                          const std::string& creature_bytes,
                          bool remove_containers,
                          const std::string& container_bytes,
                          bool remove_traces,
                          const std::string& trace_bytes,
                          bool remove_pending,
                          const std::string& pending_bytes,
                          std::vector<std::string>* errors) {
    return ProtectCreatureMember(save_dir, remove_creatures, creature_bytes, errors) &&
           ProtectContainerMember(save_dir, remove_containers, container_bytes, errors) &&
           ProtectTraceFieldMember(save_dir, remove_traces, trace_bytes, errors) &&
           PublishPendingMember(save_dir, remove_pending, pending_bytes, errors);
}

bool PublishEntityMembers(const std::filesystem::path& save_dir,
                          bool remove_creatures,
                          const std::string& creature_bytes,
                          bool remove_containers,
                          const std::string& container_bytes,
                          bool remove_traces,
                          const std::string& trace_bytes,
                          std::vector<std::string>* errors) {
    return PublishCreatureMember(save_dir, remove_creatures, creature_bytes, errors) &&
           PublishContainerMember(save_dir, remove_containers, container_bytes, errors) &&
           PublishTraceFieldMember(save_dir, remove_traces, trace_bytes, errors);
}

} // namespace

// The checkpoint format holds no queued commands, and module tasks may read state that
// only their own codec can carry. A restored session would diverge without either.
bool RuntimeCheckpoint::Boundary(const GameSession& session) {
    return session.m_worldUsable && session.m_worldSystem && session.m_waterSystem &&
           session.m_activeRegionsEnabled && session.RegionalWaterEnabled() &&
           session.IsSimulationTickBoundary() && session.HandsSettled() && !session.m_regionFault &&
           !session.m_regionalFieldView && !session.m_scentRecenterPending &&
           session.m_regionCompletedWork.empty() &&
           session.m_simulationClock.accumulator() == 0.0 &&
           session.m_simulationClock.tick_count() == session.m_worldClock.tick() &&
           session.m_worldSystem->pending_publication_chunks() == 0 &&
           session.m_simulationCommands.PendingCount() == 0 && session.m_strikes.empty() &&
           !session.m_simulationSchedule->HasUncapturedModuleTasks() &&
           !session.m_worldSystem->durable_read_failed() &&
           !GameSession::FoliageStep::PersistencePending(session);
}

std::vector<RuntimeCheckpoint::ModuleSlot>
RuntimeCheckpoint::Modules(const GameSession& session, std::vector<std::string>& not_captured) {
    std::vector<ModuleSlot> slots;
    for (const auto& module : session.m_simulationSchedule->session_modules) {
        const auto& checkpoint = module.checkpoint;
        if (!checkpoint) {
            not_captured.push_back("module " + module.owner);
            continue;
        }
        const auto& codec = *checkpoint;
        // Order matters to the simulation, so it is part of what must match. Lengths
        // keep adjacent names apart.
        std::string schedule;
        const auto text = [&](std::string_view value) {
            schedule += std::to_string(value.size()) + ':';
            schedule += value;
        };
        for (const auto& task : module.tasks) {
            text(task.id);
            text(task.phase);
            for (const auto* edges : {&task.after, &task.before}) {
                schedule += std::to_string(edges->size()) + ';';
                for (const auto& edge : *edges)
                    text(edge);
            }
        }
        slots.push_back({module.owner, codec, Persistence::StableChecksum(schedule)});
    }
    std::ranges::sort(slots, {}, &ModuleSlot::owner);
    if (session.m_scriptState)
        not_captured.emplace_back("script state");
    return slots;
}

std::string RuntimeCheckpoint::CaptureEnergy(const GameSession& session) {
    PreparedSessionEnergy energy;
    if (!PrepareSessionEnergy(session.m_energyFieldState.get(),
                              true,
                              session.m_activeRegionLedger,
                              session.GetSimulationTickCount(),
                              energy))
        throw std::runtime_error("Checkpoint energy capture refused");
    return std::move(energy.bytes);
}

// A detached snapshot owns its entire object graph. Only the owner retains the
// revision checks and live handles in SaveCompletion. Synchronous calls may borrow
// quiescent chunks and the terrain sampler until their worker boundary returns.
struct GameSession::SaveSnapshot : SaveMetadata {
    fs::path save_dir;
    fs::path m_regionDurableDirectory;
    bool canonical_save = true;
    bool full_snapshot = false;
    bool write_metadata = false;
    std::optional<std::string> owner;
    WorldStreamingState state;
    std::size_t chunks_total = 0;
    std::vector<IVec3> inventory;
    std::shared_ptr<const Systems::SHIELD_WorldSystem> sampler;
    Ecs::EntityRegistrySnapshot plant_snapshot;
    std::string creature_bytes;
    std::string container_bytes;
    std::string trace_bytes;
    std::string explored_bytes;
    std::string discovered_bytes;
    std::string component_bytes;
    ComponentRegistry components;
    std::string pending_bytes;
    ActiveRegionLedger m_activeRegionLedger;
    GroundObjectStore m_groundObjects;
    GroundNotifications notifications;
    FieldPageState m_fieldPages;
    std::optional<luminumbra::fields::EnergyFieldState> energy;

    bool Write(WorldStateSaveReport* report,
               GameSession* synchronous = nullptr,
               const SaveCompletion* completion = nullptr) const;
};

bool GameSession::CaptureSaveOwners(std::optional<std::string>& owner) const {
    if (m_continuationOptions.owner_continuation) {
        std::string reason;
        if (!CaptureOwnerContinuation(owner.emplace(), &reason))
            return RefuseWorldSave(reason);
    } else if (const auto& plan = m_continuationOptions.body_plan) {
        if (!m_bodyCustody.empty())
            return RefuseWorldSave("a spawn-only save cannot preserve held items");
        if (BodyContinuationIdentity().empty())
            return RefuseWorldSave("missing body continuation identity");
        if (!body::CanSaveSpawn(*plan, m_bodyRoster))
            return RefuseWorldSave("the current body state cannot be restored from spawn");
    }
    return true;
}

bool GameSession::CaptureSave(SaveSnapshot& snapshot, SaveCompletion& completion, bool detached) {
    if (!HandsSettled())
        return RefuseWorldSave("item transfers are still pending");
    if (!m_strikes.empty())
        return RefuseWorldSave("creature strikes are still pending");
    // Both callers quiesce streaming before taking save ownership. Publish no pending jobs.
    m_worldSystem->sync_water_authority();
    const bool full_snapshot = snapshot.full_snapshot;
    WorldStreamingState state;
    for (const auto& chunk : m_activeRegionsEnabled ? m_worldSystem->snapshot_authoritative_chunks()
                                                    : m_worldSystem->snapshot_streamed_chunks()) {
        // Incremental indexed saves regenerate unowned terrain and water. Full snapshots
        // retain the complete resident set, including clean generated chunks.
        // Dirty water has already acquired ownership above; keep all owned state,
        // including calm counters, even when its depth and flux match generation.
        if (m_activeRegionsEnabled && !full_snapshot && chunk &&
            chunk->sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
            !chunk->needs_authority() && !chunk->is_voxel_data_dirty())
            continue;
        state.insert_chunk(chunk);
    }

    auto& plant_snapshot = snapshot.plant_snapshot;
    std::string plant_error;
    if (!luminumbra::foliage::BuildPlantEntitySnapshot(m_registry, plant_snapshot, plant_error) ||
        !luminumbra::foliage::ValidatePlantEntitySnapshot(
            plant_snapshot, m_activeRegionLedger, m_groundObjects, plant_error)) {
        LUMINUMBRA_CORE_ERROR("World save refused: {}", plant_error);
        return false;
    }
    if (!PrepareCreatureSave(plant_snapshot, snapshot.creature_bytes) ||
        !PrepareContainerSave(plant_snapshot, snapshot.container_bytes) ||
        !PrepareTraceFieldSave(snapshot.trace_bytes) ||
        !snapshot.Capture(*this, snapshot.owner ? &*snapshot.owner : nullptr))
        return false;
    snapshot.explored_bytes = Persistence::SerializeExploredAreas(m_exploredAreas);
    snapshot.discovered_bytes = Persistence::SerializeDiscoveredPlaces(m_discoveredPlaces);
    snapshot.components = RegisteredComponents();
    if (std::string error; !snapshot.components.Encode(
            m_registry, ComponentScope::All, snapshot.component_bytes, error)) {
        LUMINUMBRA_CORE_ERROR("World save refused: {}", error);
        return false;
    }

    if (m_activeRegionsEnabled) {
        if (!CapturePendingMember(
                m_simulationEventBus, m_energyFieldState.get(), snapshot.pending_bytes))
            return false;
        snapshot.m_regionDurableDirectory = m_regionDurableDirectory;
        if (!m_regionDurableDirectory.empty() && m_regionDurableDirectory != snapshot.save_dir)
            snapshot.inventory = m_worldSystem->durable_chunk_inventory();
        snapshot.m_activeRegionLedger = m_activeRegionLedger;
        snapshot.notifications = CaptureGroundNotifications();
        if (!GroundObjectsToSave(snapshot.m_groundObjects, snapshot.notifications)) {
            return false;
        }
        snapshot.m_fieldPages = m_fieldPages;
    } else if (!GroundObjectsToSave(snapshot.m_groundObjects, {})) {
        return false;
    }
    if (m_energyFieldState)
        snapshot.energy.emplace(*m_energyFieldState);
    snapshot.sampler = detached ? m_worldSystem->capture_save_sampler() : m_worldSystem;

    const auto chunks = state.snapshot_chunks();
    completion.dirty_ids = state.dirty_chunk_ids();
    const bool copy_chunks =
        full_snapshot || !completion.dirty_ids.empty() ||
        (!m_regionDurableDirectory.empty() && m_regionDurableDirectory != snapshot.save_dir);
    std::vector<IVec3> covered;
    std::vector<IVec3> retired;
    for (const auto& chunk : chunks) {
        if (!chunk)
            continue;
        if (chunk->needs_authority())
            covered.push_back(chunk->get_coords());
        else if (chunk->has_pending_water_retirement())
            retired.push_back(chunk->get_coords());
        if (!detached || copy_chunks)
            snapshot.state.insert_chunk(detached ? chunk->capture_save_snapshot() : chunk);
    }
    snapshot.chunks_total = state.size();
    if (!m_transientWorld && !snapshot.canonical_save)
        return true;

    // This closure stays with the owner for detached writes. The ledger advances
    // independently of the chunks, so never replace it with an earlier tick's copy.
    auto acknowledge = Persistence::WorldSaveService::chunk_save_acknowledgement(chunks);
    completion.acknowledge = [this,
                              started = std::chrono::steady_clock::now(),
                              directory = snapshot.save_dir,
                              clock = m_worldClock,
                              tick = snapshot.tick,
                              revision = m_worldRevision,
                              pressure = m_worldSystem->persistence_request_generation(),
                              expected = m_activeRegionLedger.canonical_bytes(),
                              acknowledge = std::move(acknowledge),
                              covered = std::move(covered),
                              retired = std::move(retired)] {
        if (revision != m_worldRevision)
            return;
        acknowledge();
        if (m_activeRegionsEnabled) {
            if (m_worldClock.tick() == clock.tick() &&
                m_activeRegionLedger.canonical_bytes() == expected)
                m_activeRegionLedger.mark_saved(clock);
            m_regionDurableDirectory = directory;
            m_regionRequiresIndex = true;
            m_worldSystem->remember_durable_chunks(covered);
            m_worldSystem->forget_durable_chunks(retired);
            m_worldSystem->release_clean_parked_chunks();
            const auto elapsed = std::chrono::steady_clock::now() - started;
            RecordPersistenceSaveOutcome(
                true, std::chrono::duration<double, std::milli>(elapsed).count(), tick);
            if (m_worldSystem->persistence_request_generation() == pressure)
                m_worldSystem->clear_persistence_save_request();
        }
        if (m_farWorldAuthorityProducer) {
            m_farWorldAuthorityProducer->invalidate_source();
            m_farWorldSourceNeedsRefresh = true;
        }
    };
    return true;
}

bool GameSession::SaveSnapshot::Write(WorldStateSaveReport* report,
                                      GameSession* synchronous,
                                      const SaveCompletion* completion) const {
    WorldStateSaveReport result;
    result.chunks_total = chunks_total;
    const auto dirty_ids = state.dirty_chunk_ids();
    result.chunks_dirty = dirty_ids.size();
    if (report)
        *report = result;
    const SaveWorkScope work_report{report};
    if (const char* error = Persistence::PublicationFilesystem::SaveVolumeError(save_dir)) {
        LUMINUMBRA_CORE_ERROR("{}", error);
        return false;
    }
    const Persistence::WorldSaveService::SaveOwnership save_ownership;
    const Persistence::WorldSaveService::WorldReadScope chunk_reads;
    Persistence::WorldSaveService::SaveFactsScope save_facts(save_dir);
    if (energy)
        Persistence::WorldSaveService::reclaim_file_staging(save_dir / "aether_state.efs");
    if (!ClockConfigurationCompatible(save_dir, m_activeRegionsEnabled))
        return false;
    std::vector<std::string> errors;
    if (!Persistence::WorldSaveService::validate_save(save_dir, &errors))
        return RefuseWorldSave("invalid destination snapshot", errors);
    if (!SavedPresetCompatible(save_dir, m_savedPresetJson))
        return RefuseWorldSave("incompatible destination preset or identity");
    if (!ComponentsCompatible(save_dir, components))
        return false;

    const auto* owner_record = owner ? &*owner : nullptr;
    const auto stale = [&](const fs::path& member, const std::string& bytes) {
        return bytes.empty() && !Persistence::SavedInputFile(save_dir / member).missing();
    };
    const bool remove_creatures =
        m_activeRegionsEnabled && stale(luminumbra::ai::kCreaturePath, creature_bytes);
    const bool remove_containers = stale(Containers::kContainerStatePath, container_bytes);
    const bool remove_traces = stale(Persistence::kTraceFieldStatePath, trace_bytes);
    const bool remove_explored = stale(Persistence::kExploredAreaPath, explored_bytes);
    const bool remove_discovered = stale(Persistence::kDiscoveredPlacesPath, discovered_bytes);
    const bool remove_components = stale(Persistence::kComponentStatePath, component_bytes);
    const bool remove_pending = m_activeRegionsEnabled &&
                                stale(Persistence::SimulationPendingState::kMember, pending_bytes);
    std::error_code target_path_error;
    const auto target_directory = Filesystem::WeaklyCanonicalPath(save_dir, target_path_error);
    if (target_path_error)
        return RefuseWorldSave(target_path_error.message());
    std::error_code source_path_error;
    const auto source_directory =
        Filesystem::WeaklyCanonicalPath(m_regionDurableDirectory, source_path_error);
    const bool retarget = m_activeRegionsEnabled && !m_regionDurableDirectory.empty() &&
                          !Filesystem::PathSpellingEqual(source_directory, target_directory);
    // A new backing directory receives every resident authority before it becomes durable.
    const bool write_chunks =
        full_snapshot || !dirty_ids.empty() ||
        (retarget && std::ranges::any_of(state.snapshot_chunks(), [](const auto& chunk) {
             return chunk && chunk->needs_authority();
         }));
    // Regional saves distinguish chunk snapshots from ledger-only saves. With
    // regions disabled even a plant-only save makes the next edit incremental.
    const bool has_snapshot =
        !write_chunks || full_snapshot
            ? false
            : (m_activeRegionsEnabled ? Persistence::WorldSaveService::has_chunk_snapshot(save_dir)
                                      : Persistence::WorldSaveService::has_world_save(save_dir));
    Persistence::WorldSaveService::PreparedWorldWrite prepared_chunks;
    std::string metadata_bytes;
    Persistence::WorldSaveService::PreparedPlantWrite prepared_plants;
    Persistence::WorldSaveService::PreparedFieldWrite prepared_fields;
    bool write_fields = m_activeRegionsEnabled && !m_fieldPages.empty();
    if (m_activeRegionsEnabled && !write_fields) {
        const Persistence::SavedInputFile input(
            Persistence::WorldSaveService::field_pages_path(save_dir));
        write_fields = !input.missing();
    }
    if (!PrepareWorldMetadataTo(
            save_dir, write_metadata && !m_transientWorld, metadata_bytes, owner_record))
        return false;
    if (!prepared_plants.prepare(plant_snapshot, &errors) ||
        (write_fields && !prepared_fields.prepare(m_fieldPages, &errors)) ||
        (write_chunks &&
         !prepared_chunks.prepare(state, save_dir, !full_snapshot && has_snapshot, &errors))) {
        return RefuseWorldSave("cannot prepare snapshot members", errors);
    }
    PreparedSessionEnergy prepared_energy;
    if (!PrepareSessionEnergy(energy ? &*energy : nullptr,
                              m_activeRegionsEnabled,
                              m_activeRegionLedger,
                              tick,
                              prepared_energy))
        return false;
    std::unique_ptr<OuterSaveTransaction> outer;
    // Refuse unavailable removals before creating a journal or publishing siblings.
    // A Windows CRT reader without FILE_SHARE_DELETE must leave the save untouched.
    // This is admission only. The transaction still rechecks identity at removal.
    const SavePayloadRemovals removals{
        .field_pages = write_fields && m_fieldPages.empty(),
        .energy = prepared_energy.state.has_value() && prepared_energy.remove,
        .ground_objects = m_activeRegionsEnabled && write_metadata && !m_transientWorld &&
                          m_groundObjects.empty() && notifications.next_sequence == 0,
        .creatures = remove_creatures,
        .containers = remove_containers,
        .trace_fields = remove_traces,
        .explored_areas = remove_explored,
        .discovered_places = remove_discovered,
        .components = remove_components,
    };
    if (!AdmitSavePayloadRemovals(save_dir, removals)) {
        return false;
    }
    if (!Persistence::SaveTransaction::active_for(save_dir)) {
        outer = StartOuterSave(save_dir, m_worldClock.tick(), m_activeRegionLedger.local_anchor());
        if (!outer)
            return false;
    }

    if (m_activeRegionsEnabled && !m_regionDurableDirectory.empty() && source_path_error) {
        return RefuseWorldSave(source_path_error.message());
    }
    if (retarget &&
        !CopyDurableRegionsForSave(inventory, state, m_regionDurableDirectory, save_dir)) {
        return false;
    }

    if (retarget && write_chunks && !prepared_chunks.prepare(state, save_dir, false, &errors))
        return RefuseWorldSave("cannot prepare exported chunks", errors);
    if (prepared_energy.state.has_value()) {
        if (auto* transaction = Persistence::SaveTransaction::active_for(save_dir);
            transaction && !transaction->protect({"aether_state.efs"}, &errors))
            return RefuseWorldSave("cannot protect energy state", errors);
    }
    if (!ProtectEntityMembers(save_dir,
                              remove_creatures,
                              creature_bytes,
                              remove_containers,
                              container_bytes,
                              remove_traces,
                              trace_bytes,
                              remove_pending,
                              pending_bytes,
                              &errors) ||
        !ProtectExploredAreaMember(save_dir, remove_explored, explored_bytes, &errors) ||
        !ProtectDiscoveredPlacesMember(save_dir, remove_discovered, discovered_bytes, &errors) ||
        !ProtectComponentMember(save_dir, remove_components, component_bytes, &errors))
        return RefuseWorldSave("cannot protect snapshot members", errors);
    bool ok = true;
    if (write_chunks)
        ok = prepared_chunks.publish(&errors);
    ok = ok && PublishFarEdits(save_dir, *sampler, errors);
    // A region replacement can succeed before a later writer fails. Invalidate
    // derived authority after every chunk attempt, including partial failures,
    // so an older worker result cannot integrate against newly persisted chunks.
    if (write_chunks && synchronous) {
        for (const ChunkID id : dirty_ids) {
            if (const auto chunk = state.find_chunk(id))
                synchronous->m_worldSystem->notify_far_lod_authority_durable(chunk->get_coords());
        }
    }
    if (ok)
        ok = prepared_plants.publish(save_dir, &errors);
    if (ok)
        ok =
            PublishEntityMembers(save_dir,
                                 remove_creatures,
                                 creature_bytes,
                                 remove_containers,
                                 container_bytes,
                                 remove_traces,
                                 trace_bytes,
                                 &errors) &&
            PublishExploredAreaMember(save_dir, remove_explored, explored_bytes, &errors) &&
            PublishDiscoveredPlacesMember(save_dir, remove_discovered, discovered_bytes, &errors) &&
            PublishComponentMember(save_dir, remove_components, component_bytes, &errors);
    if (ok && write_fields)
        ok = prepared_fields.publish(save_dir, &errors);
    if (ok && prepared_energy.state.has_value()) {
        const auto energy_path = save_dir / "aether_state.efs";
        if (m_activeRegionsEnabled || Persistence::SaveTransaction::active_for(save_dir)) {
            ok = prepared_energy.remove
                     ? Persistence::WorldSaveService::remove_member(
                           save_dir, "aether_state.efs", &errors)
                     : Persistence::WorldSaveService::write_member_bytes(
                           save_dir, "aether_state.efs", prepared_energy.bytes, &errors);
        } else if (prepared_energy.remove) {
            ok = Persistence::WorldSaveService::remove_file_and_staging(energy_path);
        } else {
            ok = Persistence::WorldSaveService::write_file_durably(energy_path,
                                                                   prepared_energy.bytes);
        }
        if (ok && synchronous && !m_activeRegionsEnabled && !prepared_energy.remove &&
            (m_transientWorld || canonical_save)) {
            if (auto* transaction = Persistence::SaveTransaction::active_for(save_dir))
                transaction->defer_until_commit(
                    [synchronous, saved = *prepared_energy.state]() mutable {
                        *synchronous->m_energyFieldState = std::move(saved);
                    });
            else
                *synchronous->m_energyFieldState = std::move(*prepared_energy.state);
        }
    }
    if (!ok)
        return RefuseWorldSave("cannot publish snapshot members", errors);
    // A newly embedded preset is outside the snapshot member format. Retain
    // its creation identity until the enclosing transaction commits, so a later
    // refusal removes only this call's file and never a substituted occupant.
    std::shared_ptr<Persistence::CreatedWorldArtifacts> preset_artifacts;
    if (m_activeRegionsEnabled && write_metadata && !m_transientWorld) {
        preset_artifacts = std::shared_ptr<Persistence::CreatedWorldArtifacts>(
            new Persistence::CreatedWorldArtifacts,
            [](Persistence::CreatedWorldArtifacts* artifacts) {
                const auto error = artifacts->rollback();
                if (!error.empty())
                    LUMINUMBRA_CORE_ERROR("{}", error);
                delete artifacts;
            });
        try {
            preset_artifacts->bind_existing_root(save_dir);
            if (!PersistSavedPreset(save_dir, m_savedPresetJson, preset_artifacts.get()))
                return false;
        } catch (const std::exception& error) {
            return RefuseWorldSave(error.what());
        }
        if (auto* transaction = Persistence::SaveTransaction::active_for(save_dir))
            transaction->defer_until_commit(
                [artifacts = preset_artifacts] { artifacts->release(); });
        else
            preset_artifacts->release();
    }
    if (synchronous && (m_transientWorld || !canonical_save)) {
        // Exports can create a destination or reconcile a different world's identity.
        ok = write_metadata && !m_transientWorld
                 ? synchronous->SaveWorldMetadataTo(save_dir, nullptr, owner_record)
                 : synchronous->ReconcileWorldStateMetadataTo(save_dir, owner_record);
    } else if (!metadata_bytes.empty()) {
        // Both canonical paths publish exactly the metadata admitted before chunk encoding.
        const bool full = write_metadata || m_renderCalendar || m_weatherSchedule;
        if (full) {
            if (!ClockConfigurationCompatible(save_dir, m_activeRegionsEnabled))
                return false;
            if (!SavedPresetCompatible(save_dir, m_savedPresetJson))
                return RefuseWorldSave("incompatible destination preset or identity");
            if (!Persistence::WorldSaveService::validate_save(save_dir) ||
                !PersistSavedPreset(save_dir, m_savedPresetJson))
                return false;
        }
        if (m_activeRegionsEnabled)
            ok = Persistence::WorldSaveService::save_metadata_active_regions_and_ground_objects(
                metadata_bytes, m_activeRegionLedger, m_groundObjects, notifications, save_dir);
        else
            ok = Persistence::WorldSaveService::save_metadata(metadata_bytes, save_dir);
    }
    if (!ok)
        return false;

    if (completion && completion->acknowledge) {
        if (auto* transaction = Persistence::SaveTransaction::active_for(save_dir))
            transaction->defer_until_commit(completion->acknowledge);
        else
            completion->acknowledge();
    }
    if (outer && !outer->Commit())
        return false;
    result.saved = write_chunks;
    result.chunks_saved = write_chunks ? result.chunks_total : 0;
    if (report)
        *report = result;
    return true;
}

bool GameSession::SaveWorldStateToImpl(const std::filesystem::path& save_dir,
                                       WorldStateSaveReport* report,
                                       bool full_snapshot,
                                       bool write_metadata) {
    DrainAutosave();
    ResetSaveWork(report);
    if (!m_worldUsable || !m_worldSystem)
        return RefuseWorldSave("world unavailable");
    if (!m_strikes.empty())
        return RefuseWorldSave("creature strikes are still pending");
    if (FoliageStep::PersistencePending(*this))
        return RefuseWorldSave("foliage updates are still pending");
    if (!m_worldSystem->CheckedWaterSimWindowCursor(m_waterSystem.get()))
        return RefuseWorldSave("water scheduler is detached or replaced");
    if (!IsSimulationTickBoundary())
        return RefuseWorldSave("simulation tick in progress");
    if (!PlantCollisionsSettled())
        return RefuseWorldSave("plant collisions are not settled");
    if (const char* error = Persistence::PublicationFilesystem::SaveVolumeError(save_dir)) {
        LUMINUMBRA_CORE_ERROR("{}", error);
        return false;
    }
    // Drain before lending session state to the worker: a one-worker pool must
    // never wait for generation queued behind its own save job. Do not publish.
    m_worldSystem->quiesce_streaming_jobs_for_save();
    const auto& plan = m_continuationOptions.body_plan;
    if ((plan || m_continuationOptions.owner_continuation) && !IsSimulationTickBoundary())
        return RefuseWorldSave("simulation tick in progress");
    std::optional<std::string> owner;
    if (!CaptureSaveOwners(owner))
        return false;
    full_snapshot = full_snapshot || m_continuationOptions.owner_continuation;
    write_metadata = write_metadata || m_continuationOptions.owner_continuation || plan;
    const auto save = [&]() {
        const auto save_started = std::chrono::steady_clock::now();
        // Resolve aliases, including a trailing separator, before deciding which
        // destination may acknowledge canonical edits or change live persistence state.
        std::error_code canonical_path_error, target_path_error;
        const auto canonical_directory =
            Filesystem::WeaklyCanonicalPath(GetWorldSaveDir(), canonical_path_error);
        const auto target_directory = Filesystem::WeaklyCanonicalPath(save_dir, target_path_error);
        const bool canonical_save =
            !canonical_path_error && !target_path_error &&
            Filesystem::PathSpellingEqual(canonical_directory, target_directory);
        full_snapshot =
            full_snapshot || (m_activeRegionsEnabled && !m_transientWorld && !canonical_save);
        WorldStateSaveReport result;
        if (report) {
            *report = result;
        }
        if (!IsSimulationTickBoundary())
            return RefuseWorldSave("simulation tick in progress");
        if (!m_worldUsable || !m_worldSystem)
            return RefuseWorldSave("world unavailable");
        if (save_dir.empty())
            return RefuseWorldSave("empty save destination");
        if (target_path_error)
            return RefuseWorldSave(target_path_error.message());
        if (m_activeRegionsEnabled && (m_transientWorld || m_metadata.worldId.empty()))
            return RefuseWorldSave("active regions require a persistent world");

        struct SaveOutcome {
            GameSession& session;
            const std::chrono::steady_clock::time_point started;
            bool accepted = false;
            ~SaveOutcome() {
                if (!accepted)
                    session.RecordPersistenceSaveOutcome(
                        false,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                  started)
                            .count());
            }
        } outcome{*this, save_started, false};

        struct SourceReadFence {
            World::FarWorldAuthorityProducer* producer;
            bool previous;
            const bool& accepted;
            bool& refresh_needed;
            bool canonical;
            ~SourceReadFence() {
                if (producer) {
                    if (canonical && !accepted) {
                        producer->invalidate_source();
                        refresh_needed = true;
                    }
                    producer->fence_source_reads(previous);
                }
            }
        } source_fence{.producer = m_farWorldAuthorityProducer.get(),
                       .previous = m_farWorldAuthorityProducer &&
                                   m_farWorldAuthorityProducer->capture_status().paused,
                       .accepted = outcome.accepted,
                       .refresh_needed = m_farWorldSourceNeedsRefresh,
                       .canonical = canonical_save};
        FenceFarWorldAuthorityReads(true);
        // Rollback may restore identical committed bytes through new file handles.
        // Re-admit at the next pump after the enclosing transaction has closed.
        m_farWorldSourceNeedsRefresh = m_farWorldSourceNeedsRefresh ||
                                       (canonical_save && m_farWorldAuthorityProducer != nullptr);

        // Synchronous saves borrow resident chunks until the transaction is complete.
        m_worldSystem->quiesce_streaming_jobs_for_save();
        const Persistence::WorldSaveService::SaveOwnership ownership;
        SaveSnapshot snapshot;
        snapshot.save_dir = save_dir;
        snapshot.canonical_save = canonical_save;
        snapshot.full_snapshot = full_snapshot;
        snapshot.write_metadata = write_metadata;
        snapshot.owner = std::move(owner);
        SaveCompletion completion;
        outcome.accepted =
            CaptureSave(snapshot, completion, false) && snapshot.Write(report, this, &completion);
        return outcome.accepted;
    };
    // Joined transactions own thread-local recovery and acknowledgement state.
    // Their explicit caller retains that ownership; ordinary client saves have
    // no enclosing transaction and run all validation and I/O on the worker.
    if (Persistence::SaveTransaction::active_for(save_dir)) {
        return save();
    }
    bool saved = false;
    try {
        RunWorkerBoundary(m_jobSystem, "world-save", [&] { saved = save(); });
    } catch (const WorkerBoundaryUnavailable& error) {
        if (report) {
            *report = {};
        }
        RecordPersistenceSaveOutcome(false, 0.0);
        LUMINUMBRA_CORE_ERROR("World state save refused: {}", error.what());
        return false;
    }
    return saved;
}

bool GameSession::AutosavePending() const {
    return m_autosave != nullptr;
}

bool GameSession::AutosaveReady() const {
    return m_autosave &&
           m_autosave->writer.wait_for(std::chrono::seconds::zero()) == std::future_status::ready;
}

bool GameSession::AutosaveDeferred() {
    const bool pending = FoliageStep::PersistencePending(*this);
    if (pending && !m_autosaveDeferred)
        LUMINUMBRA_CORE_INFO("Autosave deferred while foliage updates are pending.");
    m_autosaveDeferred = pending;
    return pending;
}

bool GameSession::StartAutosave() {
    if (m_autosave)
        return RefuseWorldSave("autosave already running");
    if (!m_worldUsable || !m_worldSystem || GetWorldSaveDir().empty())
        return RefuseWorldSave("no persistent world is open for autosave");
    if (!IsSimulationTickBoundary())
        return RefuseWorldSave("simulation tick in progress");
    if (!m_strikes.empty())
        return RefuseWorldSave("creature strikes are still pending");
    if (!PlantCollisionsSettled())
        return RefuseWorldSave("plant collisions are not settled");
    if (AutosaveDeferred())
        return false;
    if (Persistence::detail::CurrentThreadOwnsSaveTransaction())
        return RefuseWorldSave("cannot start autosave inside a save transaction");

    auto pending = std::make_unique<PendingAutosave>();
    pending->previously_paused =
        m_farWorldAuthorityProducer && m_farWorldAuthorityProducer->capture_status().paused;
    FenceFarWorldAuthorityReads(true);
    try {
        auto snapshot = std::make_unique<SaveSnapshot>();
        snapshot->save_dir = GetWorldSaveDir();
        snapshot->full_snapshot = m_continuationOptions.owner_continuation;
        const auto& plan = m_continuationOptions.body_plan;
        snapshot->write_metadata = m_activeRegionsEnabled || snapshot->full_snapshot || plan;
        m_worldSystem->quiesce_streaming_jobs_for_save();
        bool captured = false;
        if (CaptureSaveOwners(snapshot->owner)) {
            const Persistence::WorldSaveService::SaveOwnership ownership;
            captured = CaptureSave(*snapshot, pending->completion, true);
        }
        if (captured) {
            // Keep the bounded I/O executor available for committed reads and digest work.
            // The single outstanding future owns and joins the dedicated writer.
            pending->writer =
                std::async(std::launch::async,
                           [inputs = std::unique_ptr<const SaveSnapshot>(std::move(snapshot))] {
                               const Persistence::WorldSaveService::DetachedWriterScope detached;
                               PendingAutosave::Result result;
                               result.success = inputs->Write(&result.report);
                               return result;
                           });
            m_autosave = std::move(pending);
            return true;
        }
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("Autosave capture failed: {}", error.what());
    }
    FenceFarWorldAuthorityReads(pending->previously_paused);
    RecordPersistenceSaveOutcome(false, 0.0);
    return false;
}

std::optional<bool> GameSession::CollectAutosave(WorldStateSaveReport& report, bool wait) {
    if (!m_autosave)
        return std::nullopt;
    if (!AutosaveReady()) {
        if (!wait)
            return std::nullopt;
        const Persistence::WorldSaveService::WriterWait waiting;
        m_autosave->writer.wait();
    }
    auto pending = std::move(m_autosave);
    PendingAutosave::Result result;
    try {
        result = pending->writer.get();
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("Autosave write failed: {}", error.what());
    } catch (...) {
        LUMINUMBRA_CORE_ERROR("Autosave write failed");
    }
    report = result.report;
    // Streaming may have dispatched new jobs since capture. Fence them before
    // updating collision admission and parked residency, without activating them.
    m_worldSystem->quiesce_streaming_jobs_for_save();
    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    for (const auto id : pending->completion.dirty_ids)
        m_worldSystem->notify_far_lod_authority_durable(Chunk::decode_id(id));
    if (result.success) {
        pending->completion.acknowledge();
    } else {
        RecordPersistenceSaveOutcome(false, 0.0);
        if (m_farWorldAuthorityProducer) {
            m_farWorldAuthorityProducer->invalidate_source();
            m_farWorldSourceNeedsRefresh = true;
        }
    }
    FenceFarWorldAuthorityReads(pending->previously_paused);
    return result.success;
}

void GameSession::DrainAutosave() {
    WorldStateSaveReport report;
    CollectAutosave(report, true);
}

bool GameSession::LoadWorldState() {
    if (m_transientWorld)
        return m_worldSystem && m_worldUsable;
    return LoadWorldStateFrom(GetWorldSaveDir());
}

bool GameSession::LoadWorldStateFrom(const std::filesystem::path& save_dir) {
    DrainAutosave();
    if (FoliageStep::LoadPending(*this) || !IsSimulationTickBoundary())
        return false;
    if (!m_worldUsable || !m_worldSystem || save_dir.empty() ||
        !m_worldSystem->CheckedWaterSimWindowCursor(m_waterSystem.get())) {
        return false;
    }

    LoadedWorldState state;
    if (!ReadWorldStateFrom(save_dir, state)) {
        // Recovery refusal leaves the faulted session available for another replacement.
        if (!m_regionFault) {
            if (!state.input_refused && !m_continuationOptions.body_plan) {
                DisableFarWorldAuthorityProducer();
                ++m_worldRevision;
                m_lastLoadedChunkCount = 0;
                m_restoredWorldSnapshot = false;
                m_worldUsable = false;
                // Refused snapshots invalidate resident chunks, but never publish staged members.
                m_worldSystem->clear_world(m_physicsSystem.get());
            }
        }
        return false;
    }
    if (!AdmitSessionCreatures(state.creatures,
                               m_distantPolicy.get(),
                               state.ledger ? &*state.ledger : nullptr,
                               m_worldOpenError))
        return false;
    if (state.continuation && HasUnboundCreatureControllers(m_registry)) {
        m_worldOpenError = "Owner continuation cannot replace unbound creature controllers.";
        return false;
    }
    if (m_weatherSchedule || state.weather_schedule) {
        state.weather_system = PrepareWeatherSystem(
            static_cast<int>(m_numericSeed), state.weather_schedule, m_worldOpenError);
        if (!state.weather_system) {
            return false;
        }
    }
    if (!AdmitRosterReplacement(state))
        return false;
    AdoptWorldStateFrom(save_dir, state);
    return true;
}

bool GameSession::ReadWorldStateFrom(const fs::path& save_dir,
                                     LoadedWorldState& state,
                                     bool resetting_clock) {
    const Persistence::WorldSaveService::SaveOwnership ownership;
    std::vector<std::string> recovery_errors;
    if (!Persistence::SaveTransaction::active_for(save_dir) &&
        Persistence::recover_pending_journal(save_dir, &recovery_errors) ==
            Persistence::RecoveryOutcome::Failed) {
        state.input_refused = true;
        m_worldOpenError =
            recovery_errors.empty() ? "Saved-world recovery failed." : recovery_errors.front();
        return false;
    }
    return ReadPreparedWorldState(save_dir,
                                  CaptureWorldPreparationOptions(),
                                  state,
                                  m_worldOpenError,
                                  resetting_clock,
                                  {},
                                  resetting_clock ? nullptr : m_energyFieldState.get());
}

void FrozenAuthority::Adopt(ActiveRegionLedger& candidate,
                            const GroundObjectStore& objects,
                            const FieldPageState& pages,
                            const luminumbra::fields::EnergyFieldState* values,
                            const luminumbra::ai::CreatureSnapshot& creatures,
                            const std::filesystem::path& directory,
                            bool indexed,
                            const WorldStreamingState& chunks,
                            std::span<const IVec3> durable,
                            const std::stop_token& stop) {
    if (!candidate.needs_frozen_projection_adoption())
        return;
    const auto owner_of = [](const IVec3& coords) {
        RegionKey key;
        Persistence::WorldSaveService::region_coords_for_chunk(coords, key.x, key.z);
        return key;
    };
    const FrozenAuthority authority{candidate, objects, pages, values};
    // Index the validated candidate once. A legacy save may contain disk-only
    // chunks that were intentionally excluded from the boot residency set.
    std::map<RegionKey, Persistence::RegionDigestInputs> inputs;
    for (const auto& chunk : chunks.snapshot_chunks())
        if (chunk)
            inputs[owner_of(chunk->get_coords())].live.push_back(chunk);
    for (const auto& coords : durable)
        inputs[owner_of(coords)].durable.push_back(coords);
    std::map<RegionKey, luminumbra::ai::CreatureSnapshot> by_owner;
    for (const auto& creature : creatures.entities) {
        const auto& owner = creature.components.at("Region").at("data");
        by_owner[{owner.at("owner_x").get<int>(), owner.at("owner_z").get<int>()}]
            .entities.push_back(creature);
    }
    Persistence::RegionDigestOperation operation(directory, indexed);
    candidate.adopt_frozen_projection([&](RegionKey key) {
        if (stop.stop_requested())
            throw std::runtime_error("Saved-world validation cancelled.");
        auto& region = inputs[key];
        region.require_index = indexed;
        const auto found = by_owner.find(key);
        authority.Project(key,
                          region,
                          found == by_owner.end()
                              ? std::string{}
                              : luminumbra::ai::SerializeCreatureSnapshot(found->second));
        return operation.digest(key, region);
    });
}

namespace {
bool ReadBodySpawn(const GameSession::WorldPreparationOptions& options,
                   const nlohmann::json& metadata,
                   bool missing,
                   bool resetting_clock,
                   Vec3& spawn,
                   std::string& error) {
    if (missing || !metadata.is_object() || options.body_identity.empty() ||
        (metadata.contains("authorityRulesRevision") &&
         metadata.at("authorityRulesRevision") !=
             luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision) ||
        (metadata.contains("presetIdentity") &&
         metadata.at("presetIdentity") != options.saved_preset_checksum)) {
        error = "Saved-input admission refused: incompatible body world identity.";
        return false;
    }
    if (!metadata.contains("owner_continuation")) {
        // A headless host places its own avatars in a world without saved bodies.
        if (!options.body_plan->player.valid())
            return true;
        if (!metadata.contains("spawnPoint") ||
            (!resetting_clock && !metadata.contains("presetIdentity"))) {
            error = "Saved-input admission refused: missing body spawn or identity.";
            return false;
        }
        const auto& anchor = metadata.at("spawnPoint");
        int axis = 0;
        for (const auto* name : {"x", "y", "z"}) {
            if (!anchor.contains(name) || !anchor.at(name).is_number()) {
                error = "Saved-input admission refused: malformed body spawn.";
                return false;
            }
            spawn[axis++] = anchor.at(name).get<float>();
        }
    }
    return true;
}

bool CompatibleControllerGroup(const GameSession::WorldPreparationOptions& options,
                               const Persistence::OwnerContinuation& saved) {
    World::ControllerDescriptor descriptor;
    // Every saved avatar has the controller kind of the local player.
    const auto* first = saved.player            ? &saved.player->state
                        : saved.avatars.empty() ? nullptr
                                                : &saved.avatars.front().physics;
    if (first && !World::DescribeController(*first, descriptor))
        return false;
    if (!options.body_plan)
        return !descriptor.biped;
    // An empty group has no controller. A session host saves one while nobody is in it.
    return (descriptor.biped || !first) &&
           options.body_plan->player.valid() == saved.player.has_value() &&
           options.body_plan->avatars.size() == saved.avatars.size();
}

// Decodes the saved owner continuation from world metadata, if present, and checks that it
// matches the requested load options. A continuation refusal never invalidates live state.
bool AdmitSavedOwnerContinuation(const GameSession::WorldPreparationOptions& options,
                                 const nlohmann::json& metadata,
                                 bool weather_scheduled,
                                 std::shared_ptr<Persistence::OwnerContinuation>& continuation,
                                 bool& input_refused,
                                 std::string& error) {
    if (!metadata.contains("owner_continuation"))
        return true;
    continuation = std::make_shared<Persistence::OwnerContinuation>();
    input_refused = true; // Continuation refusals never invalidate live state.
    const auto& value = metadata.at("owner_continuation");
    if (!options.owner_continuation || !value.is_string() ||
        !Persistence::DecodeOwnerContinuation(value.get_ref<const std::string&>(), *continuation)) {
        error = "Saved-input admission refused: unsupported or invalid owner continuation.";
        return false;
    }
    if (continuation->version == 1) {
        error = "Saved-input admission refused: legacy owner continuation v1 lacks exact "
                "ambient and resident state.";
        return false;
    }
    if (!CompatibleControllerGroup(options, *continuation)) {
        error = "Saved-input admission refused: incompatible exact controller.";
        return false;
    }
    if (continuation->ambient.has_value() != (!options.active_regions && !weather_scheduled) ||
        continuation->world_seed != options.owner_world_seed ||
        continuation->preset_identity != options.owner_preset_identity ||
        (options.owner_roster_count &&
         continuation->avatars.size() != *options.owner_roster_count) ||
        continuation->moving_anchor != options.owner_moving_anchor ||
        continuation->water_smoke != options.owner_water_smoke) {
        error = "Saved-input admission refused: unsupported, invalid or conflicting owner "
                "continuation.";
        return false;
    }
    return true;
}

// Reads world_info.json for owner admission: the terrain mesher revision, the body spawn for
// body loads and the saved owner continuation. Refusals set `input_refused` where the
// caller must keep the live session intact.
bool ReadSavedOwnerMetadata(const fs::path& save_dir,
                            const GameSession::WorldPreparationOptions& options,
                            bool resetting_clock,
                            const std::stop_token& stop,
                            bool weather_scheduled,
                            Persistence::DestructionRoster& destructibles,
                            Destruction::FractureLibrary& fractures,
                            std::uint32_t& terrain_mesher_revision,
                            std::optional<int>& farming_seeds,
                            std::shared_ptr<Persistence::OwnerContinuation>& continuation,
                            bool& input_refused,
                            Vec3& spawn,
                            std::string& error) {
    nlohmann::json metadata;
    std::string bytes;
    bool missing = false;
    if (!Persistence::ReadSavedJson(save_dir / "world_info.json",
                                    Persistence::SavedInputLimits::kMetadataBytes,
                                    metadata,
                                    missing,
                                    true,
                                    nullptr,
                                    stop,
                                    &bytes)) {
        input_refused = true;
        error = "Saved-input admission refused: unreadable owner metadata.";
        return false;
    }
    // Both inventory layouts need the host to adopt the entire saved roster.
    // In-place loads and checkpoints do not run OpenSessionRecord.
    const bool adopting_players =
        resetting_clock && options.body_plan && options.body_plan->takes_saved_avatars;
    const auto players = metadata.find(Persistence::kSessionPlayersKey);
    if (players != metadata.end()) {
        const auto record = players->is_string()
                                ? std::string_view(players->get_ref<const std::string&>())
                                : std::string_view{};
        if (!AdmitSessionRecord(record, error, adopting_players, options.items.get())) {
            input_refused = true;
            return false;
        }
    }
    if (!missing && metadata.contains(kSessionInventoryKey) && !adopting_players) {
        input_refused = true;
        error = "Saved-input admission refused: session inventory needs host adoption.";
        return false;
    }
    if (!missing && metadata.contains("farmingInventory")) {
        int seeds = 0;
        if (!luminumbra::game::ParseFarmingInventory(bytes, seeds, error)) {
            input_refused = true;
            return false;
        }
        farming_seeds = seeds;
    }
    if (!missing &&
        !Persistence::read_destructibles(metadata, options.fractures, destructibles, error)) {
        // Only consult installed kits when this host has not registered a saved set yet.
        fractures = options.fractures;
        if (error != "destruction.unregistered" ||
            !Persistence::load_installed_fractures(options.root_path, fractures, error) ||
            !Persistence::read_destructibles(metadata, fractures, destructibles, error)) {
            input_refused = true;
            error = "Saved-input admission refused: " + error;
            return false;
        }
    }
    if (!missing)
        terrain_mesher_revision = ReadTerrainMesherRevision(metadata);
    if (options.body_plan) {
        input_refused = true;
        if (!ReadBodySpawn(options, metadata, missing, resetting_clock, spawn, error))
            return false;
    }
    return missing || AdmitSavedOwnerContinuation(
                          options, metadata, weather_scheduled, continuation, input_refused, error);
}
} // namespace

bool GameSession::LoadedWorldState::FinishBodyAdmission(const WorldPreparationOptions& options,
                                                        bool resetting_clock,
                                                        Vec3 spawn,
                                                        std::string& error) {
    if (continuation) {
        if (!owner_physics || !GameSession::StageBodyOwners(*owner_physics,
                                                            *continuation,
                                                            *options.body_plan,
                                                            options.body_identity,
                                                            ground_objects,
                                                            body_owners.emplace(),
                                                            error,
                                                            true))
            return false;
    } else if (!options.body_plan->player.valid()) {
        body_owners.emplace(); // A headless host adds its avatars after boot.
    } else {
        // Follow the same absolute clock choice as the saved ambient fields.
        auto tick = resetting_clock ? 0 : options.simulation_tick;
        if (options.active_regions)
            tick = clock.tick();
        else if (weather_schedule)
            tick = weather_schedule_tick;
        else if (legacy_ambient_tick)
            tick = legacy_ambient_tick;
        if (!body::AdmitSpawn(*options.body_plan, spawn, tick, body_owners.emplace(), error))
            return false;
    }
    if (!body_owners)
        return false;
    for (const auto& entry : body_owners->roster.entries()) {
        const auto i = body_participants.size();
        body_participants.push_back(
            {.key = entry.ledger.state().key, .load = body_owners->loads.at(i)});
    }
    return true;
}

bool GameSession::LoadedWorldState::AdmitItems(const luminumbra::game::ItemCatalogue* items,
                                               const SessionPlayers* players,
                                               std::set<std::uint64_t>& identities,
                                               std::string& error) const {
    for (const auto& plant : plants.entities) {
        identities.insert(plant.entity_id);
    }
    for (const auto& creature : creatures.entities) {
        identities.insert(creature.id);
    }
    for (const auto& container : containers.containers) {
        identities.insert(container.id);
    }
    for (const auto& [id, object] : ground_objects.objects()) {
        identities.insert(id);
    }
    std::span<const body::HeldContinuation> custody;
    if (body_owners) {
        custody = body_owners->custody;
    }
    const auto cursor = ledger ? ledger->next_persistent_id() : plants.next_id;
    return AdmitItemRecords(components,
                            custody,
                            ground_objects,
                            containers.containers,
                            items,
                            item_tick,
                            cursor,
                            identities,
                            error,
                            players);
}

bool GameSession::ReadPreparedContainers(const fs::path& save_dir,
                                         const WorldPreparationOptions& options,
                                         LoadedWorldState& state,
                                         std::string& error,
                                         const std::stop_token& stop) {
    if (const Persistence::SavedInputFile input(save_dir / Containers::kContainerStatePath);
        !input.missing()) {
        // Present state is admitted whole or refused: a world must not lose containers silently.
        state.input_refused = true;
        std::string bytes;
        std::string detail;
        if (!options.container_tables) {
            error = "Saved-input admission refused: container state requires container tables.";
            return false;
        }
        if (!input.read(bytes, Containers::kMaxPersistedBytes, stop)) {
            error = stop.stop_requested()
                        ? "Saved-world validation cancelled."
                        : "Saved-input admission refused: unreadable container state.";
            return false;
        }
        if (!Containers::ValidateContainerMemberFraming(bytes, detail) ||
            !Containers::LoadContainerSnapshot(bytes,
                                               options.container_tables->definitions,
                                               options.container_tables->items,
                                               state.containers,
                                               detail)) {
            error = "Saved-input admission refused: " + detail;
            return false;
        }
        // A regional session draws container ids from its ledger, so they are admitted against it
        // even when the save carried no ledger of its own (the save service checked the rest).
        if (state.ledger) {
            auto refusal = Persistence::ValidateContainerIdentities(state.containers,
                                                                    *state.ledger,
                                                                    state.ground_objects,
                                                                    state.plants,
                                                                    state.creatures);
            if (!refusal.empty()) {
                error = std::move(refusal);
                return false;
            }
        }
        state.input_refused = false;
    }
    return true;
}

bool GameSession::ReadPreparedWorldState(
    const fs::path& save_dir,
    const WorldPreparationOptions& options,
    LoadedWorldState& state,
    std::string& error,
    bool resetting_clock,
    const std::stop_token& stop,
    const luminumbra::fields::EnergyFieldState* current_energy) {
    const Persistence::SavedJsonReadScope json_reads;
    const Persistence::WorldSaveService::WorldReadScope chunk_reads;
    const Persistence::WorldSaveService service;
    const auto cancelled = [&] {
        if (!stop.stop_requested())
            return false;
        error = "Saved-world validation cancelled.";
        return true;
    };
    if (cancelled())
        return false;
    std::vector<std::string> errors;
    if (Persistence::journal_pending(save_dir)) {
        const Persistence::WorldSaveService::SaveOwnership ownership;
        if (Persistence::recover_pending_journal(save_dir, &errors) ==
            Persistence::RecoveryOutcome::Failed) {
            state.input_refused = true;
            error = FirstErrorOr(errors, "Saved-world recovery failed.");
            return false;
        }
    }
    if (!Persistence::ReadWeatherSchedule(save_dir,
                                          state.weather_schedule,
                                          state.weather_schedule_tick,
                                          &errors,
                                          stop,
                                          &state.weather_schedule_anchor)) {
        error = FirstErrorOr(errors, "Corrupt weather schedule.");
        // Preserve legacy damaged-snapshot invalidation, including an unscheduled session
        // refusing a future metadata container version. Schedule admission failures leave
        // the live session intact.
        state.input_refused = options.owner_continuation || options.weather_schedule ||
                              error.find("weather schedule") != std::string::npos ||
                              error.starts_with("Saved-input admission refused:");
        return false;
    }
    if (!Persistence::WorldSaveService::load_plant_entities(
            state.plants, save_dir, &errors, stop) ||
        !luminumbra::foliage::ValidatePlantEntitySnapshot(state.plants)) {
        error = FirstErrorOr(errors, "Saved-input admission refused: invalid plant snapshot.");
        // Plant admission can also return the world's control-file refusal.
        // Preserve the same damaged-snapshot handling as load_world below.
        state.input_refused = options.owner_continuation ||
                              error.starts_with("Saved-input admission refused:") ||
                              error.starts_with("Corrupt plant authority:");
        return false;
    }
    Vec3 spawn{};
    if (!ReadSavedOwnerMetadata(save_dir,
                                options,
                                resetting_clock,
                                stop,
                                state.weather_schedule != nullptr,
                                state.destructibles,
                                state.fractures,
                                state.terrain_mesher_revision,
                                state.farming_seeds,
                                state.continuation,
                                state.input_refused,
                                spawn,
                                error))
        return false;
    // Continuations retain exactly the quiesced resident set, including empty.
    // Ordinary regional loads retain the bounded 25-by-25 spawn footprint.
    std::unordered_set<ChunkID> wanted;
    if (state.continuation) {
        wanted.insert(state.continuation->resident_chunks.begin(),
                      state.continuation->resident_chunks.end());
    } else {
        for (const auto& coords : options.wanted_chunks)
            wanted.insert(Chunk::calculate_id(coords));
    }
    state.requires_index = Persistence::snapshot_index_exists(save_dir);
    if (cancelled())
        return false;
    Persistence::SimulationPendingState pending;
    state.snapshot_present =
        service.load_world(state.chunks,
                           save_dir,
                           errors,
                           stop,
                           (options.active_regions || state.continuation) ? &wanted : nullptr,
                           options.active_regions ? &state.durable_inventory : nullptr,
                           nullptr,
                           options.active_regions && options.regional_water,
                           &state.creatures,
                           options.active_regions ? &pending : nullptr);
    if (!state.snapshot_present && !errors.empty()) {
        error = errors.front();
        state.input_refused =
            state.continuation ||
            error.find(Persistence::SimulationPendingState::kMember) != std::string::npos ||
            error.find("Saved-input admission refused:") == 0 ||
            error.find("Corrupt regional energy record:") == 0 ||
            error.find("far overlay") != std::string::npos ||
            error.starts_with("inconsistent snapshot: aether_state.efs") ||
            error.find("Corrupt creature authority:") == 0 ||
            error.find("Corrupt container authority:") == 0 ||
            error.find("Corrupt trace field:") == 0 || error.find("Corrupt explored areas:") == 0 ||
            error.find(Persistence::kExploredAreaPath) != std::string::npos ||
            error.starts_with("Corrupt discovered places:") ||
            error.find(Persistence::kDiscoveredPlacesPath) != std::string::npos ||
            error.starts_with("Corrupt component state:") ||
            error.find(Persistence::kComponentStatePath) != std::string::npos ||
            error.find(Persistence::kTraceFieldStatePath) != std::string::npos ||
            error.find(luminumbra::ai::kCreaturePath) != std::string::npos ||
            error.find("Corrupt plant authority:") == 0;
        for (const std::string& diagnostic : errors)
            LUMINUMBRA_CORE_ERROR("World state load failed: {}", diagnostic);
        return false;
    }

    if (cancelled())
        return false;
    bool requires_active_regions = false;
    if (!Persistence::WorldSaveService::read_clock_metadata(save_dir,
                                                            state.clock,
                                                            requires_active_regions,
                                                            &errors,
                                                            &state.ambient_anchor,
                                                            &state.render_calendar,
                                                            &state.water_sim_cursor,
                                                            stop,
                                                            &state.legacy_ambient_tick) ||
        (requires_active_regions && !options.active_regions)) {
        error = FirstErrorOr(errors,
                             "Incompatible configuration: this world requires sim.active_regions.");
        state.input_refused = state.continuation ||
                              error.find("Saved-input admission refused:") == 0 ||
                              error.find("Corrupt regional energy record:") == 0 ||
                              error.find("Corrupt plant authority:") == 0;
        return false;
    }
    if (cancelled())
        return false;
    if (state.continuation && state.weather_schedule &&
        state.continuation->simulation_tick != state.weather_schedule_tick) {
        state.input_refused = true;
        error = "Saved-input admission refused: owner continuation weather clock disagreement.";
        return false;
    }
    if (options.active_regions) {
        if (state.continuation && state.continuation->simulation_tick != state.clock.tick()) {
            state.input_refused = true;
            error = "Saved-input admission refused: owner continuation clock disagreement.";
            return false;
        }
        // Presentation-only saves recorded the calendar but no simulation tick.
        if (state.render_calendar)
            state.clock = WorldClock(0, *state.render_calendar);
        // A legacy scheduled save has an absolute tick even without a regional clock.
        // Seed migration before loading either an absent or an older ledger and
        // its energy cadence. Admission already checked any explicit clock agrees.
        if (state.weather_schedule)
            state.clock.set_tick(state.weather_schedule_tick);
        state.ledger.emplace(options.ledger_config);
        if (!Persistence::WorldSaveService::load_active_regions(
                *state.ledger, save_dir, &errors, state.clock, stop)) {
            error = FirstErrorOr(errors, ActiveRegionLedger::kCorruptMessage);
            return false;
        }
        if (!state.ledger->reserve_persistent_ids(state.plants.next_id)) {
            state.input_refused = true;
            error = "Corrupt plant authority: invalid allocator cursor.";
            return false;
        }
        GroundNotifications notifications;
        if (!Persistence::WorldSaveService::load_ground_objects(state.ground_objects,
                                                                save_dir,
                                                                state.ledger->next_persistent_id(),
                                                                &errors,
                                                                stop,
                                                                &notifications)) {
            state.input_refused = true;
            error = FirstErrorOr(errors, "Corrupt ground objects.");
            return false;
        }
        try {
            for (auto& event : notifications.events)
                pending.events.push_back(std::move(event));
            state.pending = luminumbra::simulation::OrderedEventBus::prepare_pending(
                std::move(pending.events),
                std::max(notifications.next_sequence, pending.next_sequence));
        } catch (const std::exception& failure) {
            state.input_refused = true;
            error = failure.what();
            return false;
        }
        if (!Persistence::WorldSaveService::load_field_pages(
                state.field_pages, save_dir, &errors, stop)) {
            state.input_refused = true;
            error = FirstErrorOr(errors, "Corrupt field pages.");
            return false;
        }
        const auto& history_records = state.ledger->records();
        const auto admit_history_owner = [&](RegionKey owner) {
            const auto found = history_records.find(owner);
            if (found == history_records.end() || found->second.state == RegionState::Frozen) {
                return true;
            }
            if (FoliageHistoryExpired(
                    found->second, state.ledger->foliage_completion(owner), state.clock.tick())) {
                state.input_refused = true;
                error = "Pending foliage history cannot be loaded.";
                return false;
            }
            return true;
        };
        for (const bool soil : {true, false}) {
            const auto& channel = soil ? state.field_pages.soil() : state.field_pages.irrigation();
            for (const auto& [key, page] : channel.pages()) {
                if (!admit_history_owner(
                        FieldPageState::region_of_scent_cell({key.x * 16, key.z * 16}))) {
                    return false;
                }
            }
        }
        // Save/load only: admitted page and plant limits bound these owner lookups.
        // Use the same explicit-owner precedence as live participant selection.
        for (const auto& plant : state.plants.entities) {
            if (cancelled())
                return false;
            if (plant.name != "plant")
                continue;
            const auto* owner = luminumbra::foliage::pp_detail::ComponentData(plant, "PlantRegion");
            const auto* transform =
                luminumbra::foliage::pp_detail::ComponentData(plant, "Transform");
            if (owner) {
                if (!admit_history_owner({owner->at("owner_x").get<std::int32_t>(),
                                          owner->at("owner_z").get<std::int32_t>()})) {
                    return false;
                }
            } else if (transform) {
                const Vec3 position{transform->at("x").get<float>(),
                                    transform->at("y").get<float>(),
                                    transform->at("z").get<float>()};
                if (ActiveRegionLedger::valid_anchor(position) &&
                    !admit_history_owner(ActiveRegionLedger::region_at(position))) {
                    return false;
                }
            }
        }
        if (options.scheduler_override && state.ledger->config() != *options.scheduler_override) {
            error = "Incompatible configuration: persisted region scheduler differs "
                    "from explicit override.";
            return false;
        }
    }

    if (cancelled())
        return false;
    if (!ReadPreparedContainers(save_dir, options, state, error, stop))
        return false;

    if (cancelled())
        return false;
    if (!LoadTraceFieldMemberForSession(
            save_dir, stop, state.trace_field, state.input_refused, error)) {
        return false;
    }
    if (!Persistence::ReadExploredAreaMember(
            save_dir,
            stop,
            Persistence::WorldSaveService::kTerrainGenerationRevision,
            state.explored_areas,
            error)) {
        state.input_refused = !stop.stop_requested();
        return false;
    }
    if (!Persistence::ReadDiscoveredPlacesMember(save_dir, stop, state.discovered_places, error)) {
        state.input_refused = !stop.stop_requested();
        return false;
    }
    if (!Persistence::ReadComponentMember(save_dir, stop, state.components, error)) {
        state.input_refused = !stop.stop_requested();
        return false;
    }
    if (std::string detail; !options.components.Admit(state.components, detail, true)) {
        state.input_refused = true;
        error = "Saved-input admission refused: " + detail;
        return false;
    }

    if (options.active_regions && !options.aether_state &&
        !Persistence::SavedInputFile(save_dir / "aether_state.efs").missing()) {
        state.input_refused = true;
        error = "Incompatible configuration: regional energy state requires sim.aether_state.";
        return false;
    }
    const auto tick_base =
        state.continuation       ? state.continuation->simulation_tick
        : options.active_regions ? state.clock.tick()
        : state.weather_schedule ? state.weather_schedule_tick
        : state.legacy_ambient_tick != 0
            ? state.legacy_ambient_tick
            : (resetting_clock || options.weather_schedule ? 0 : options.simulation_tick);
    state.item_tick = tick_base;
    for (const auto& container : state.containers.containers) {
        for (const auto& stack : container.state.store.slots) {
            if (stack.state.made_tick > tick_base) {
                state.input_refused = true;
                error = "Saved-input admission refused: future batch in a container.";
                return false;
            }
        }
    }
    if (options.aether_state) {
        if (cancelled())
            return false;
        const Persistence::SavedInputFile input(save_dir / "aether_state.efs");
        // Only the synchronous snapshot wrapper supplies existing energy. Worker
        // preparation passes nullptr and never reads a live session object.
        // Regional absence always denotes the default two channels.
        if (current_energy && !options.active_regions)
            state.energy.emplace(*current_energy);
        else
            state.energy.emplace(2);
        if (input.missing()) {
            state.energy->ResetEmptyAtTick(tick_base);
        } else {
            std::string record;
            const auto maximum = options.active_regions && !state.ledger->energy_ages().empty()
                                     ? luminumbra::fields::EnergyFieldState::kMaxRegionalRecordBytes
                                     : luminumbra::fields::kEnergyReadRecordBytes;
            const bool readable = options.active_regions
                                      ? input.read(record, maximum, stop)
                                      : Persistence::ReadSavedEnergy(input, record, stop);
            bool decoded = readable && options.active_regions &&
                           state.energy->DeserializeRegionalRecord(record);
            if (readable && !decoded &&
                (!options.active_regions || state.ledger->energy_ages().empty())) {
                decoded = state.energy->DeserializeRecord(record, tick_base);
                if (decoded && options.active_regions) {
                    decoded = state.energy->MigrateLegacyCadence(
                        *state.ledger, state.clock, options.energy_anchor);
                }
            }
            if (!decoded) {
                state.input_refused = true;
                error = options.active_regions ? "Corrupt regional energy record: expected EFS1 "
                                                 "cadence offset 0 with matching ARL energy ages."
                                               : "Saved-input admission refused: malformed energy "
                                                 "record or compatibility limit "
                                                 "(16 channels, 8192 pages, 360218644 bytes).";
                return false;
            }
        }
        if (options.active_regions && !state.energy->ValidateRegionalOwners(
                                          state.ledger->records(), state.ledger->energy_ages())) {
            state.input_refused = true;
            error =
                "Corrupt regional energy record: expected EFS1 cadence offset 0 with matching ARL "
                "energy ages.";
            return false;
        }
    }

    if (!QueuePendingDeposits(pending, state.energy, error)) {
        state.input_refused = true;
        return false;
    }

    // Validate every chunk before adopting any state. A malformed lattice must
    // never become an invitation to regenerate over authoritative disk bytes.
    constexpr std::size_t kFullSdfLattice =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    for (const auto& chunk : state.chunks.snapshot_chunks()) {
        if (cancelled())
            return false;
        if (chunk && !chunk->sdf_data.empty() && chunk->sdf_data.size() != kFullSdfLattice) {
            error = "corrupt world chunk SDF lattice";
            LUMINUMBRA_CORE_ERROR("World open refused: {}", error);
            return false;
        }
    }
    if (state.continuation && !PrepareContinuationResidency(state.chunks,
                                                            state.continuation->resident_chunks,
                                                            state.durable_inventory,
                                                            stop,
                                                            error)) {
        return false;
    }
    if (state.continuation) {
        // Rebuild derived terrain before restoring contacts. The isolated
        // sampler uses the saved preset/seed and the admitted authority, including
        // cold edits. It never consults the world being replaced.
        if (!options.owner_terrain) {
            state.input_refused = true;
            error = "Saved-input admission refused: missing terrain sampler.";
            return false;
        }
        entt::registry plants;
        if (options.scene_solids &&
            !luminumbra::foliage::ApplyPlantEntitySnapshot(plants, state.plants)) {
            state.input_refused = true;
            error = "Saved-input admission refused: invalid plants.";
            return false;
        }
        const auto grown_trunks = World::GrownTrunks(plants);
        const auto make_sampler = [&](bool durable) {
            auto sampler = std::make_unique<Systems::SHIELD_WorldSystem>(
                nullptr,
                nullptr,
                *options.owner_terrain,
                static_cast<int>(options.owner_world_seed));
            PinRecordedStart(*sampler, options.owner_spawn_point);
            if (durable) {
                sampler->set_durable_residency(true);
                sampler->set_durable_chunk_loader(
                    [&](const IVec3& coords) {
                        return Persistence::WorldSaveService::read_chunk(
                                   save_dir, coords, state.requires_index)
                            .chunk;
                    },
                    {});
                sampler->replace_durable_chunks(state.durable_inventory);
            }
            for (const auto& source : state.chunks.snapshot_chunks()) {
                if (source && source->has_terrain_authority())
                    sampler->adopt_streamed_chunk(source);
            }
            if (options.rock_fields)
                sampler->set_rock_field(options.rock_fields(*sampler));
            if (options.scene_solids) {
                auto solids = options.scene_solids(*sampler);
                solids->SetGrown(grown_trunks);
                sampler->set_scene_solids(std::move(solids));
            }
            return sampler;
        };
        // Legacy chunk bodies belong to worlds without durable residency, and a
        // durable sampler would make the physics system ignore their restore.
        // The simulation columns are rebuilt against the durable sampler below.
        auto sampler = make_sampler(false);
        auto physics = std::make_unique<Systems::PhysicsSystem>();
        physics->startup();
        physics->set_world_system(sampler.get());
        bool restored = true;
        for (const auto& terrain : state.continuation->terrain) {
            const auto chunk = state.chunks.find_chunk(terrain.chunk_id);
            if (cancelled() || !chunk ||
                !physics->add_chunk_collision(*chunk, JPH::BodyID(terrain.body_id)) ||
                physics->chunk_collision_body(terrain.chunk_id) != JPH::BodyID(terrain.body_id)) {
                restored = false;
                break;
            }
        }
        std::unique_ptr<Systems::SHIELD_WorldSystem> durable_sampler;
        if (restored && options.active_regions) {
            durable_sampler = make_sampler(true);
            physics->set_world_system(durable_sampler.get());
        }
        restored =
            restored && physics->restore_simulation_terrain(state.continuation->simulation_terrain);
        Systems::PhysicsSystem::OwnerContinuation(*physics).attach_world_system(nullptr);
        Systems::PhysicsSystem::BodySetState bodies;
        bodies.slot_count = state.continuation->slot_count;
        bodies.free_slots = state.continuation->free_slots;
        bodies.owners.reserve(state.continuation->bodies.size());
        for (const auto& body : state.continuation->bodies) {
            bodies.owners.push_back(body.state);
        }
        std::vector<JPH::BodyID> body_ids(bodies.owners.size());
        restored = restored && physics->restore_body_owners(bodies, body_ids);
        if (restored && !options.body_plan) {
            // C2 owns capsule adoption, reference checks and allocator validation.
            // All frozen bodies are already present, so no future reservations are needed.
            Systems::PhysicsSystem::OwnerContinuation owners(*physics);
            for (const auto& avatar : state.continuation->avatars) {
                std::size_t index = 0;
                if (!restored || cancelled() ||
                    !owners.restore_avatar_owner(avatar.physics, index)) {
                    restored = false;
                    break;
                }
            }
            const auto& saved_player = state.continuation->player;
            if (restored && saved_player.has_value()) {
                const auto& player = *saved_player;
                restored = owners.restore_player_owner(player.state);
                const auto actual = physics->get_player_position();
                for (int axis = 0; axis < 3; ++axis) {
                    restored = restored && std::bit_cast<std::uint32_t>(actual[axis]) ==
                                               std::bit_cast<std::uint32_t>(player.anchor[axis]);
                }
            }
        }
        if (!restored) {
            state.input_refused = true;
            error = "Saved-input admission refused: owner continuation topology.";
            return false;
        }
        state.owner_physics = std::move(physics);
    }
    if (options.body_plan && !state.FinishBodyAdmission(options, resetting_clock, spawn, error)) {
        state.input_refused = true;
        return false;
    }
    std::set<std::uint64_t> identities;
    if (!state.AdmitItems(options.items.get(), nullptr, identities, error)) {
        state.input_refused = true;
        return false;
    }
    if (!AdoptFrozenProjection(state, save_dir, stop, error)) {
        state.input_refused = true;
        return false;
    }
    return !cancelled();
}

bool GameSession::AdoptCheckpoint(const std::shared_ptr<WorldPreparation>& prepared,
                                  std::vector<ComponentBlock> components,
                                  std::uint64_t tick) {
    if (prepared && prepared->ready) {
        auto& saved = prepared->loaded;
        if (!saved.continuation || saved.item_tick != tick) {
            m_worldOpenError = "Checkpoint tick or owner mismatch";
            return false;
        }
        // Checkpoint components travel separately from the other world members.
        // Join them to the candidate so every item is admitted before publication.
        saved.components = std::move(components);
        saved.checkpoint = true;
    }
    return AdoptPreparedWorld(prepared);
}

// Full opening replaces the world. Only in-session adoption has live residents
// outside the saved roster, or a newer allocator cursor which must survive.
bool GameSession::AdmitRosterReplacement(LoadedWorldState& saved) {
    if (!HandsSettled() || (!saved.body_owners && !m_bodyCustody.empty()) ||
        (!saved.checkpoint && m_sessionPlayers && m_sessionPlayers->actions().HasItems())) {
        m_worldOpenError = "Cannot replace only part of the current item custody.";
        return false;
    }
    // Check against the incoming cursor before reconciling it with the live allocator.
    std::set<std::uint64_t> ids;
    if (!saved.AdmitItems(Items(), m_sessionPlayers, ids, m_worldOpenError)) {
        return false;
    }
    const auto next = std::max(saved.plants.next_id, m_activeRegionLedger.next_persistent_id());
    const auto refuse = [this]() {
        m_worldOpenError = "Corrupt plant authority: conflicting participant identity or capacity.";
        return false;
    };
    if (saved.ledger && !saved.ledger->reserve_persistent_ids(next))
        return refuse();
    for (const auto entity : m_registry.view<const Components::SimulationIdentityComponent>()) {
        // Live containers are reconciled against the saved container snapshot on adoption.
        if (m_registry.all_of<Components::PlantTag>(entity) ||
            m_registry.all_of<Containers::ContainerComponent>(entity) ||
            (m_activeRegionsEnabled &&
             m_registry.all_of<Components::CreatureComponent, Components::CreatureRegionComponent>(
                 entity)))
            continue;
        const auto id = m_registry.get<Components::SimulationIdentityComponent>(entity).id;
        if (!simulation::IsValidSimulationId(id) ||
            id >= m_activeRegionLedger.next_persistent_id() || !ids.insert(id).second)
            return refuse();
    }
    auto residents = m_registry.storage<entt::entity>().free_list() -
                     m_registry.view<Components::PlantTag>().size();
    if (m_activeRegionsEnabled) {
        for (const auto entity :
             m_registry.view<Components::CreatureComponent, Components::CreatureRegionComponent>())
            if (!m_registry.all_of<Components::PlantTag>(entity))
                --residents;
    }
    if (saved.plants.entities.size() + saved.creatures.entities.size() +
            saved.destructibles.size() >
        entt::entt_traits<entt::entity>::entity_mask - residents)
        return refuse();
    saved.plants.next_id = next;
    return true;
}

void GameSession::AdoptWorldStateFrom(const fs::path& save_dir, LoadedWorldState& saved) {
    ClearHandRequests();
    DisableFarWorldAuthorityProducer();
    if (saved.owner_physics) {
        m_worldSystem->quiesce_streaming_jobs_for_save();
        m_worldSystem->clear_world(m_physicsSystem.get());
        if (m_physicsSystem) {
            m_physicsSystem->set_world_system(nullptr);
        }
        m_physicsSystem = std::move(saved.owner_physics);
        Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem)
            .attach_world_system(m_worldSystem.get());
    }
    if (saved.body_owners) {
        ResetBodyRoster();
        m_bodyRoster = std::move(saved.body_owners->roster);
        m_bodyParticipants = std::move(saved.body_participants);
        m_bodyCustody = std::move(saved.body_owners->custody);
    }
    m_restoredOwnerContinuation = std::move(saved.continuation);
    if (m_restoredOwnerContinuation) {
        m_ownerOrigin = m_restoredOwnerContinuation->origin;
        m_ownerAnchor = m_restoredOwnerContinuation->anchor;
        m_ownerStreamTick = m_restoredOwnerContinuation->stream_tick;
        m_ownerAnchorSet = true;
        // The validated resident set is adopted below. Do not expand it on the first update.
        m_worldSystem->finish_continuation_adoption();
    }

    // All refusing readers have passed; publish the staged state together.
    GetFarmingController() = {};
    m_hadFarmingInventory = saved.farming_seeds.has_value();
    if (saved.farming_seeds)
        GetFarmingController().seeds = *saved.farming_seeds;
    m_registry.ctx().erase<luminumbra::foliage::FarmingReplayGate>();
    m_foliageStep.reset();
    m_plantTerrainCache.reset();
    m_lastLoadedChunkCount = 0;
    m_restoredWorldSnapshot = false;
    // Owner physics was restored above after clearing the previous world. A
    // second clear would destroy its admitted collision horizon and BodyIDs.
    if (RegionalWaterEnabled() && !m_restoredOwnerContinuation) {
        m_worldSystem->clear_world(m_physicsSystem.get());
    }
    m_fieldPages = std::move(saved.field_pages);
    m_traceField = std::move(saved.trace_field);
    m_exploredAreas = std::move(saved.explored_areas);
    m_discoveredPlaces = std::move(saved.discovered_places);
    m_placeSearch.clear();
    ClearTraceObserverState();
    m_renderCalendar = saved.render_calendar;
    const bool replace_weather = m_weatherSchedule || saved.weather_schedule;
    m_weatherSchedule = std::move(saved.weather_schedule);
    if (replace_weather) {
        // Installation passed before publication; restoration may move backwards in time.
        m_weatherSystem = std::move(saved.weather_system);
        ApplyWeatherRainWiring();
    }
    if (saved.ledger) {
        m_ambientFieldAnchor = saved.ambient_anchor.value_or(m_metadata.spawnPoint);
        // Interrupted pairs may have an older ledger. Rebase without scheduling.
        saved.ledger->restore_clock(saved.clock);
        ReplaceActiveRegionLedger(std::move(*saved.ledger));
        m_groundObjects = std::move(saved.ground_objects);
        m_simulationEventBus.install_pending(std::move(saved.pending));
        if (!m_activeRegionLedger.local_anchor())
            m_activeRegionLedger.try_set_local_anchor(m_metadata.spawnPoint);
        m_regionDurableDirectory = save_dir;
        m_regionRequiresIndex = saved.requires_index;
        m_worldSystem->replace_durable_chunks(saved.durable_inventory);
        m_regionSchedule = {};
        m_regionWork.clear();
        m_regionCompletedWork.clear();
        m_regionFault.reset();
        m_replicatedSimulationAnchors.reset();
        RestoreWorldClock(saved.clock);
    }
    if (!saved.ledger && replace_weather) {
        m_simulationClock.reset(m_weatherSchedule ? saved.weather_schedule_tick : 0);
        if (m_weatherSchedule) {
            m_ambientFieldAnchor = saved.weather_schedule_anchor;
            RestoreAmbientFieldsAtTick(saved.weather_schedule_tick);
        } else {
            // Match a fresh legacy load: all three ambient constructors seed tick
            // zero at the origin, with emission-only aether and no wind advection.
            const int world_seed = static_cast<int>(m_numericSeed);
            m_windFieldSystem = std::make_unique<Systems::WindFieldSystem>(world_seed);
            m_aetherFieldSystem = std::make_unique<Systems::AetherFieldSystem>(world_seed);
        }
    }
    if (!saved.ledger && !replace_weather && !m_activeRegionsEnabled &&
        !m_restoredOwnerContinuation && saved.legacy_ambient_tick != 0) {
        // A regions-off save without a weather schedule records the tick its
        // ambient fields had reached. Re-derive wind, weather and Aether at that
        // tick through the same restoration the regional clock uses, and resume
        // the simulation clock there, so the reloaded fields match the saved ones.
        m_simulationClock.reset(saved.legacy_ambient_tick);
        m_ambientFieldAnchor = m_metadata.spawnPoint;
        RestoreAmbientFieldsAtTick(saved.legacy_ambient_tick);
    }
    if (saved.ledger && m_weatherSchedule && m_weatherSystem && m_windFieldSystem) {
        // The respawn and ambient anchors may have changed since weather's saved tick.
        m_weatherSystem->RestoreAtTick(
            saved.weather_schedule_tick, saved.weather_schedule_anchor, *m_windFieldSystem);
    }
    if (m_energyFieldState && saved.energy)
        *m_energyFieldState = std::move(*saved.energy);
    if (m_restoredOwnerContinuation && !m_activeRegionsEnabled) {
        m_simulationClock.reset(m_restoredOwnerContinuation->simulation_tick);
        const auto& ambient_state = m_restoredOwnerContinuation->ambient;
        if (ambient_state.has_value()) {
            const auto& ambient = *ambient_state;
            m_weatherSystem->RestoreContinuation(ambient, *m_windFieldSystem);
            m_ambientFieldAnchor = ambient.anchor;
            m_aetherFieldSystem->Update(ambient.tick,
                                        ambient.anchor,
                                        ambient.constructor_state ? nullptr
                                                                  : m_windFieldSystem.get());
        }
    }
    Containers::ReplaceContainerSnapshot(m_registry, saved.containers);
    m_destruction.reset_world();
    for (auto& entry : saved.fractures)
        m_destruction.register_fracture(std::move(entry.second));
    Persistence::replace_destructibles(m_registry, saved.destructibles);
    auto& loaded = saved.chunks;
    std::size_t adopted = 0;
    std::size_t remeshed_for_revision = 0;
    for (const auto& chunk : loaded.snapshot_chunks()) {
        if (!chunk || (m_activeRegionsEnabled && !m_restoredOwnerContinuation &&
                       !chunk->needs_authority() && !chunk->has_pending_water_retirement())) {
            continue;
        }

        // A continuation restores physics before adoption, including satisfied
        // collision work that required no body. Retain its saved flag: BodyID
        // presence alone cannot reconstruct that state. Ordinary loads rebuild
        // colliders. In-flight mesh jobs never survive either kind of load.
        if (!m_restoredOwnerContinuation) {
            chunk->has_collision.store(false, std::memory_order_release);
        }
        chunk->pending_mesh_ready.store(false, std::memory_order_release);
        chunk->pending_mesh_failed.store(false, std::memory_order_release);
        chunk->pending_lod.store(-1, std::memory_order_release);
        chunk->pending_mesh_vertices.clear();
        chunk->pending_mesh_indices.clear();
        chunk->pending_water_mesh_vertices.clear();
        chunk->pending_water_mesh_indices.clear();

        // Chunks saved mid-transition (Loading/Meshing/Unloading) settle to a
        // stable state; Ready and Idle are restored verbatim (a Ready chunk
        // with an empty mesh is a legitimate air chunk).
        // Meshes baked by an older terrain mesher (or one this build cannot vouch for) are
        // dropped and the chunk is queued for a fresh mesh. A Ready chunk with an empty mesh
        // is queued too: the older mesher could have left a hole where a surface was.
        if (saved.terrain_mesher_revision != World::MarchingCubes::kTerrainMesherRevision &&
            chunk->discard_terrain_mesh_for_remesh()) {
            ++remeshed_for_revision;
        }
        const bool has_mesh = !chunk->mesh_vertices.empty() && !chunk->mesh_indices.empty();
        const ChunkState state = chunk->get_state();
        if (state != ChunkState::Ready && state != ChunkState::Idle) {
            chunk->set_state(has_mesh ? ChunkState::Ready : ChunkState::Idle);
        }

        if (m_worldSystem->adopt_streamed_chunk(chunk)) {
            ++adopted;
        }
    }

    if (remeshed_for_revision > 0) {
        LUMINUMBRA_CORE_INFO(
            "Terrain mesher revision {} (current {}): {} saved chunk meshes dropped for remesh",
            saved.terrain_mesher_revision,
            World::MarchingCubes::kTerrainMesherRevision,
            remeshed_for_revision);
    }

    // Legacy boot-time water-resolution migration (regional water defers resizing
    // to funded preparation): a save written at another
    // sim resolution (sim.water_high_res flipped between sessions) must converge
    // BEFORE the first live tick. Left to the live path it would resize at
    // MAX_WATER_RESIZES_PER_TICK=1 while the seam pass — which hard-gates on equal
    // resolution — walls off water at every mixed seam for thousands of ticks. One
    // uncapped pass here (the boot-settle cap-lifting idea applied to resizes) is
    // deterministic: each chunk's integer-bilinear mm resample is a pure function of
    // its loaded state + worldgen + the session resolution. Matching saves resize
    // nothing — the default path stays byte-identical.
    {
        const std::size_t migrated = m_worldSystem->MigrateWaterSimResolution();
        if (migrated > 0) {
            LUMINUMBRA_CORE_INFO(
                "Water-resolution migration: {} loaded chunks resized to {}x{} before first tick",
                migrated,
                m_worldSystem->debug_water_sim_resolution(),
                m_worldSystem->debug_water_sim_resolution());
        }
    }

    if (!saved.ledger && !m_activeRegionLedger.reserve_persistent_ids(saved.plants.next_id))
        throw std::logic_error("Admitted plant cursor could not be restored");
    // Release outgoing creature IDs before replacing plants. An ID may have
    // changed roles across snapshots.
    if (m_activeRegionsEnabled) {
        const auto old =
            m_registry.view<Components::CreatureComponent, Components::CreatureRegionComponent>();
        std::vector<entt::entity> stale(old.begin(), old.end());
        m_registry.destroy(stale.begin(), stale.end());
    }
    if (!luminumbra::foliage::ApplyPlantEntitySnapshot(m_registry, saved.plants))
        throw std::logic_error("Admitted plant roster could not be restored");
    if (m_activeRegionsEnabled) {
        if (!saved.creatures.entities.empty())
            luminumbra::ai::ApplyCreatureSnapshot(m_registry, saved.creatures);
        SyncCreatureRegions();
    }
    RegisteredComponents().Restore(m_registry, saved.components);

    // Restore the farming refusal before input can reach an unfinished window,
    // including the interval between loading and the first simulation update.
    FoliageStep::Initialize(*this);
    m_grownTrunks.Reset();
    m_plantScanShared = false;
    if (!PublishGrownTrunks(GetSimulationTickCount()))
        throw std::runtime_error("Could not restore plant collisions");

    // Commit the validated cursor only after every refusing load step passes.
    m_worldSystem->SetWaterSimWindowCursor(saved.water_sim_cursor);
    m_lastLoadedChunkCount = adopted;
    // An empty initial snapshot is still a fresh world. Cold canonical water
    // may exist only in the durable inventory, outside the retained footprint.
    m_restoredWorldSnapshot =
        saved.snapshot_present && (loaded.size() > 0 || !saved.durable_inventory.empty());
    LUMINUMBRA_CORE_INFO("World state loaded: {} chunks adopted ({} in snapshot) from {}",
                         adopted,
                         loaded.size(),
                         Filesystem::GenericUtf8PathString(save_dir));
}

std::string GameSession::GenerateWorldId() {
    auto now = std::chrono::system_clock::now();
    auto timestamp =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();

    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(1000, 9999);

    std::stringstream ss;
    ss << "world_" << timestamp << "_" << dis(gen);
    return ss.str();
}

uint32_t GameSession::StringToSeed(const std::string& seedStr) {
    return ResolveWorldSeed(seedStr, kSeedConversionVersion);
}

#if defined(_WIN32)
namespace {

// Split a command line with the C runtime's argv rules, so the result matches the
// narrow argv the server parsed. The program name toggles quotes without escapes.
// Arguments map 2n backslashes before a quote to n plus a delimiter and 2n+1 to n
// plus a literal quote; "" inside quotes is a literal quote. CommandLineToArgvW
// differs on that last rule ("a""""b" is a""b here but a"b there).
std::vector<std::wstring> CrtCommandLineArguments(std::wstring_view line) {
    const auto at = [&](std::size_t index) {
        return index < line.size() ? line[index] : L'\0';
    };
    const auto blank = [](wchar_t unit) {
        return unit == L' ' || unit == L'\t';
    };
    std::vector<std::wstring> arguments(1);
    std::size_t p = 0;
    bool quoted = false;
    for (; p < line.size() && (quoted || !blank(line[p])); ++p) {
        if (line[p] == L'"') {
            quoted = !quoted;
        } else {
            arguments.front().push_back(line[p]);
        }
    }
    for (;;) {
        while (blank(at(p)))
            ++p;
        if (p >= line.size())
            break;
        std::wstring argument;
        quoted = false;
        for (;;) {
            std::size_t slashes = 0;
            while (at(p) == L'\\') {
                ++p;
                ++slashes;
            }
            bool copy = true;
            if (at(p) == L'"') {
                if (slashes % 2 == 0) {
                    if (quoted && at(p + 1) == L'"') {
                        ++p;
                    } else {
                        copy = false;
                        quoted = !quoted;
                    }
                }
                slashes /= 2;
            }
            argument.append(slashes, L'\\');
            if (p >= line.size() || (!quoted && blank(line[p])))
                break;
            if (copy)
                argument.push_back(line[p]);
            ++p;
        }
        arguments.push_back(std::move(argument));
    }
    return arguments;
}

} // namespace

std::optional<std::string>
WorldSeedFromWindowsCommandLine(const wchar_t* command_line, int argument_count, int seed_index) {
    if (command_line == nullptr || seed_index < 2 || seed_index >= argument_count)
        return std::nullopt;
    // Windows command lines are bounded to 32767 UTF-16 units including NUL.
    // Enforce that bound before splitting it into arguments.
    constexpr std::size_t kCommandLineUnits = 32767;
    std::size_t command_length = 0;
    while (command_length < kCommandLineUnits && command_line[command_length] != L'\0')
        ++command_length;
    if (command_length == 0 || command_length == kCommandLineUnits)
        return std::nullopt;
    const auto arguments = CrtCommandLineArguments(std::wstring_view(command_line, command_length));
    if (arguments.size() != static_cast<std::size_t>(argument_count) ||
        arguments[static_cast<std::size_t>(seed_index) - 1] != L"--seed")
        return std::nullopt;
    const std::wstring_view seed(arguments[static_cast<std::size_t>(seed_index)]);
    if (seed.empty())
        return std::string{};
    if (seed.size() > Persistence::SavedInputLimits::kWorldSeedBytes)
        return std::nullopt;
    const int length = static_cast<int>(seed.size());
    const int bytes = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, seed.data(), length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0 ||
        static_cast<std::size_t>(bytes) > Persistence::SavedInputLimits::kWorldSeedBytes)
        return std::nullopt;
    // At most 4 KiB, measured in UTF-8 bytes before allocation.
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8,
                            WC_ERR_INVALID_CHARS,
                            seed.data(),
                            length,
                            utf8.data(),
                            bytes,
                            nullptr,
                            nullptr) != bytes)
        return std::nullopt;
    return utf8;
}
#endif

// scent/foraging grid <-> world helpers. The field is kScentFieldCells wide, cell
// kScentCellSize, centered on the spawn anchor (ScentOriginFor). Used by the client colony spawner.
float GameSession::ScentCellSize() const {
    return kScentCellSize;
}
int GameSession::ScentFieldCells() const {
    return kScentFieldCells;
}
int GameSession::ScentWorldToCellX(float world_x) const {
    return static_cast<int>(std::lround((world_x - ScentDomainOrigin(true)) / kScentCellSize));
}
int GameSession::ScentWorldToCellZ(float world_z) const {
    return static_cast<int>(std::lround((world_z - ScentDomainOrigin(false)) / kScentCellSize));
}
float GameSession::ScentCellToWorldX(int cell_x) const {
    return ScentDomainOrigin(true) + static_cast<float>(cell_x) * kScentCellSize;
}
float GameSession::ScentCellToWorldZ(int cell_z) const {
    return ScentDomainOrigin(false) + static_cast<float>(cell_z) * kScentCellSize;
}

void GameSession::InitializeScentField(const Vec3& /*anchor*/) {
    m_scentField = std::make_unique<luminumbra::ai::ScentField>(
        kScentFieldCells, kScentFieldCells, kScentFieldChannels);
    if (m_activeRegionsEnabled) {
        m_scentField->BindSessionAdmission(*this);
        RestoreRegionalScent();
    }
    LUMINUMBRA_CORE_INFO("Scent field initialized: {}x{} cells, {} channel(s), cell_size={}",
                         kScentFieldCells,
                         kScentFieldCells,
                         kScentFieldChannels,
                         kScentCellSize);
}

float GameSession::ScentDomainOrigin(bool x_axis) const {
    const auto& anchor = m_metadata.spawnPoint;
    const float coordinate = x_axis ? anchor.x : anchor.z;
    return ScentOriginFor(m_activeRegionsEnabled ? std::floor(coordinate) : coordinate);
}

RegionKey GameSession::ScentCellOwner(int x, int z) const {
    return FieldPageState::region_of_scent_cell(
        {static_cast<std::int32_t>(ScentDomainOrigin(true)) + x,
         static_cast<std::int32_t>(ScentDomainOrigin(false)) + z});
}

bool GameSession::ScentOwnerDue(RegionKey owner) const {
    const auto& records = m_activeRegionLedger.records();
    const auto found = records.find(owner);
    if (found == records.end() || found->second.state == RegionState::Frozen) {
        return false;
    }
    const auto& record = found->second;
    return m_regionSchedule.ledger_records != 0 && m_regionSchedule.tick == m_worldClock.tick() &&
           record.last_decision == m_regionSchedule.tick && record.cadence_shift < 63 &&
           (m_regionSchedule.tick & ((std::uint64_t{1} << record.cadence_shift) - 1)) ==
               record.cadence_phase;
}

bool GameSession::ScentCellDue(int x, int z) const {
    if (m_regionFault || !m_scentField ||
        !ActiveRegionLedger::valid_anchor(m_metadata.spawnPoint) || !m_scentField->in_bounds(x, z))
        return false;
    RefreshScentDueCache();
    return m_scentDueCache.Allows(ScentCellOwner(x, z));
}

bool GameSession::ScentEdgeOpen(int x, int z, int nx, int nz) const {
    const auto source = ScentCellOwner(x, z), destination = ScentCellOwner(nx, nz);
    if (source == destination)
        return ScentCellDue(x, z);
    return ScentOwnerDue(source) && ScentOwnerDue(destination);
}

void GameSession::RefreshScentDueCache() const {
    if (m_scentDueCacheValid) {
        return;
    }
    m_scentDueCache.Refresh(
        kScentFieldCells,
        [this](int x, int z) { return ScentCellOwner(x, z); },
        [this](RegionKey owner) { return ScentOwnerDue(owner); });
    m_scentDueCacheValid = true;
}

void GameSession::RebaseForagingCells(int dx, int dz) {
    const auto shift = [](std::int32_t value, int delta) {
        return static_cast<std::int32_t>(
            std::clamp(static_cast<std::int64_t>(value) + delta,
                       static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()),
                       static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max())));
    };
    for (auto&& [entity, ant] :
         m_registry.view<Luminumbra::Components::ForagerComponent>().each()) {
        ant.cell_x = shift(ant.cell_x, dx);
        ant.cell_z = shift(ant.cell_z, dz);
        ant.home_x = shift(ant.home_x, dx);
        ant.home_z = shift(ant.home_z, dz);
    }
    for (auto&& [entity, food] :
         m_registry.view<Luminumbra::Components::FoodSourceComponent>().each()) {
        food.cell_x = shift(food.cell_x, dx);
        food.cell_z = shift(food.cell_z, dz);
    }
}

void GameSession::SetSpawnPoint(const Vec3& requested) {
    // Saving on exit records the standing eye here. Like the save itself, it must
    // wait for the next tick if testing that eye would require a new publication.
    if (!PlantCollisionsSettled())
        return;
    const Vec3 new_spawn = SpawnClearOfRocks(requested);
    const auto previous = m_metadata.spawnPoint;
    m_metadata.spawnPoint = new_spawn;
    m_preparedInitialChunks.reset();
    if (!m_activeRegionsEnabled || !m_scentField) {
        return;
    }
    if (ActiveRegionLedger::valid_anchor(previous) && ActiveRegionLedger::valid_anchor(new_spawn)) {
        const int dx = static_cast<int>(ScentOriginFor(std::floor(previous.x))) -
                       static_cast<int>(ScentDomainOrigin(true));
        const int dz = static_cast<int>(ScentOriginFor(std::floor(previous.z))) -
                       static_cast<int>(ScentDomainOrigin(false));
        if (dx == 0 && dz == 0) {
            return;
        }
        RebaseForagingCells(dx, dz);
    }
    RestoreRegionalScent();
    m_scentRecenterPending = m_scentRecenterPending || m_simulationBatchInProgress;
}

void GameSession::RestoreRegionalScent() {
    if (!m_activeRegionsEnabled || !m_scentField)
        return;
    m_scentDueCacheValid = false;
    const bool valid_anchor = ActiveRegionLedger::valid_anchor(m_metadata.spawnPoint);
    const auto origin_x = valid_anchor ? static_cast<std::int32_t>(ScentDomainOrigin(true)) : 0;
    const auto origin_z = valid_anchor ? static_cast<std::int32_t>(ScentDomainOrigin(false)) : 0;
    for (int x = 0; x < kScentFieldCells; ++x) {
        for (int z = 0; z < kScentFieldCells; ++z) {
            const auto values =
                valid_anchor ? m_fieldPages.scent_at({origin_x + x, origin_z + z}) : ScentCell{};
            for (int channel = 0; channel < kScentFieldChannels; ++channel) {
                m_scentField->RestoreCell(
                    channel,
                    x,
                    z,
                    std::bit_cast<double>(values[static_cast<std::size_t>(channel)]));
            }
        }
    }
}

void GameSession::CaptureRegionalScent(FieldPageState*& fields) {
    m_scentCapture.resize(static_cast<std::size_t>(kScentFieldCells) * kScentFieldCells);
    auto& cells = m_scentCapture;
    for (int x = 0; x < kScentFieldCells; ++x)
        for (int z = 0; z < kScentFieldCells; ++z)
            for (int channel = 0; channel < kScentFieldChannels; ++channel)
                cells[static_cast<std::size_t>(x) * kScentFieldCells + static_cast<std::size_t>(z)]
                     [static_cast<std::size_t>(channel)] =
                         std::bit_cast<std::uint64_t>(m_scentField->Sample(channel, x, z));
    if (!fields) {
        if (!m_scentCandidate) {
            m_scentCandidate = std::make_unique<FieldPageState>();
        }
        fields = m_scentCandidate.get();
        fields->begin_weather_update(m_fieldPages);
    }
    fields->reuse_scent_buffers(m_scentChangeBuffers);
    ScentWindowWork work;
    if (!fields->stage_scent_window(m_fieldPages,
                                    {static_cast<std::int32_t>(ScentDomainOrigin(true)),
                                     static_cast<std::int32_t>(ScentDomainOrigin(false))},
                                    kScentFieldCells,
                                    cells,
                                    work,
                                    [this](RegionKey owner) {
                                        const auto& records = m_activeRegionLedger.records();
                                        const auto found = records.find(owner);
                                        // Thawed owners retain historical digests; only Frozen
                                        // owners still use them as authority.
                                        return found != records.end() &&
                                               found->second.state != RegionState::Frozen;
                                    })) {
        // Capacity pressure cannot latch a scheduler fault. Discard the unadmitted window
        // and retry on a later tick, preserving both frozen bytes and the live projection.
        fields->reuse_scent_buffers(m_scentChangeBuffers);
        if (fields == m_scentCandidate.get()) {
            fields = nullptr;
        }
        RestoreRegionalScent();
        return;
    }
    for (const auto& [owner, updates] : work)
        m_regionCompletedWork.push_back(RegionWork{owner, 0, 0, 0, updates});
    m_regionalFieldView = &*fields;
}

bool GameSession::AdvanceNearScent(FieldPageState*& fields) {
    const auto* admission = m_activeRegionsEnabled
                                ? m_registry.ctx().find<luminumbra::ai::CreatureTickAdmission>()
                                : nullptr;
    const bool scent_active = HasScentParticipants();
    const auto foragers = m_registry.view<const Luminumbra::Components::ForagerComponent>();
    const bool foraging_active =
        std::any_of(foragers.begin(), foragers.end(), [this, &foragers](const auto entity) {
            const auto& ant = foragers.get<const Luminumbra::Components::ForagerComponent>(entity);
            return !m_activeRegionsEnabled || ScentCellDue(ant.cell_x, ant.cell_z);
        });
    const bool interior = scent_active || foraging_active;
    if (!m_scentField || (!interior && !HasScentBorderWork()))
        return scent_active;
    if (scent_active)
        luminumbra::ai::RunScentDepositOnTick(m_registry,
                                              *m_scentField,
                                              ScentDomainOrigin(true),
                                              ScentDomainOrigin(false),
                                              kScentCellSize,
                                              admission);
    if (foraging_active)
        luminumbra::ai::RunForagingOnTick(m_registry, *m_scentField, m_foragingTuning, admission);
    double wind_cx = 0.0, wind_cz = 0.0;
    if (kScentWindAdvectionScale != 0.0 && m_windFieldSystem) {
        const auto wind = m_windFieldSystem->SampleWind(m_metadata.spawnPoint);
        const double scale = kScentWindAdvectionScale * m_simulationClock.fixed_dt() /
                             static_cast<double>(kScentCellSize);
        wind_cx = static_cast<double>(wind.x) * scale;
        wind_cz = static_cast<double>(wind.y) * scale;
    }
    luminumbra::ai::detail::ScentStepGates gates;
    if (m_activeRegionsEnabled) {
        static_assert(kScentFieldCells * kScentCellSize < 512.0f);
        gates = luminumbra::ai::detail::CacheNearScentGates(
            kScentFieldCells,
            [this](int x, int z) { return ScentCellOwner(x, z); },
            [this, interior](int x, int z) { return interior && ScentCellDue(x, z); },
            [this](int x, int z, int nx, int nz) { return ScentEdgeOpen(x, z, nx, nz); });
    }
    m_scentField->Step(kScentDiffusionRate,
                       kScentDiffusionIterations,
                       kScentEvaporation,
                       wind_cx,
                       wind_cz,
                       gates.participants,
                       gates.exchange);
    m_scentField->Clamp(kScentTauMin, kScentTauMax, gates.participants);
    if (m_activeRegionsEnabled)
        CaptureRegionalScent(fields);
    return scent_active;
}

bool GameSession::HasScentBorderWork() const {
    if (!m_activeRegionsEnabled || !m_scentField || m_regionFault ||
        !ActiveRegionLedger::valid_anchor(m_metadata.spawnPoint))
        return false;
    const auto foragers = m_registry.view<const Luminumbra::Components::ForagerComponent>();
    const bool near_forager =
        std::any_of(foragers.begin(), foragers.end(), [this, &foragers](const auto entity) {
            const auto& ant = foragers.get<const Luminumbra::Components::ForagerComponent>(entity);
            return m_scentField->in_bounds(ant.cell_x, ant.cell_z);
        });
    if (!HasScentParticipants(false) && !near_forager)
        return false;
    // Owners are axis-aligned and far larger than the grid, so each axis has at most one boundary.
    int boundary_x = -1, boundary_z = -1;
    for (int i = 0; i + 1 < kScentFieldCells; ++i) {
        if (boundary_x < 0 && ScentCellOwner(i, 0) != ScentCellOwner(i + 1, 0))
            boundary_x = i;
        if (boundary_z < 0 && ScentCellOwner(0, i) != ScentCellOwner(0, i + 1))
            boundary_z = i;
    }
    const auto differs = [this](int x, int z, int nx, int nz) {
        if (!ScentEdgeOpen(x, z, nx, nz))
            return false;
        for (int channel = 0; channel < kScentFieldChannels; ++channel)
            if (m_scentField->Sample(channel, x, z) != m_scentField->Sample(channel, nx, nz))
                return true;
        return false;
    };
    for (int i = 0; i < kScentFieldCells; ++i) {
        if (boundary_x >= 0 && differs(boundary_x, i, boundary_x + 1, i))
            return true;
        if (boundary_z >= 0 && differs(i, boundary_z, i, boundary_z + 1))
            return true;
    }
    return false;
}

bool GameSession::HasScentParticipants(bool require_due) const {
    const auto eligible = [this, require_due](const Vec3& position) {
        if (!m_activeRegionsEnabled)
            return true;
        const float x = position.x - ScentDomainOrigin(true);
        const float z = position.z - ScentDomainOrigin(false);
        return std::isfinite(x) && std::isfinite(z) && x >= 0 && z >= 0 && x < kScentFieldCells &&
               z < kScentFieldCells &&
               (!require_due || ScentCellDue(static_cast<int>(x), static_cast<int>(z)));
    };
    {
        auto emitters = m_registry.view<const Luminumbra::Components::TransformComponent,
                                        const Luminumbra::Components::SensableComponent>();
        for (auto e : emitters) {
            const auto& s = emitters.get<const Luminumbra::Components::SensableComponent>(e);
            if (s.scent_channel >= 0 && s.scent_deposit > 0.0f &&
                eligible(
                    emitters.get<const Luminumbra::Components::TransformComponent>(e).position)) {
                return true;
            }
        }
    }
    {
        auto sensors = m_registry.view<const Luminumbra::Components::TransformComponent,
                                       const Luminumbra::Components::ScentSenseComponent>();
        for (auto e : sensors) {
            const auto& s = sensors.get<const Luminumbra::Components::ScentSenseComponent>(e);
            if (s.channel >= 0 &&
                eligible(
                    sensors.get<const Luminumbra::Components::TransformComponent>(e).position)) {
                return true;
            }
        }
    }
    return false;
}

std::string GameSession::ComputeScentSubHash() const {
    if (!m_scentField ||
        (!HasScentParticipants(false) && (!m_activeRegionsEnabled || !m_fieldPages.has_scent()))) {
        return {};
    }

    std::ostringstream bytes;
    bytes << "scent:v1:" << m_scentField->width() << ':' << m_scentField->height() << ':'
          << m_scentField->channels() << ':' << std::setprecision(17);
    for (int ch = 0; ch < m_scentField->channels(); ++ch) {
        for (int z = 0; z < m_scentField->height(); ++z) {
            for (int x = 0; x < m_scentField->width(); ++x) {
                const double v = m_scentField->Sample(ch, x, z);
                if (v != 0.0) {
                    bytes << ch << ',' << x << ',' << z << '=' << v << ';';
                }
            }
        }
    }
    return Persistence::StableChecksum(bytes.str());
}

void GameSession::AssignPlantIdentity(entt::registry& registry, entt::entity plant) {
    if (registry.all_of<Components::SimulationIdentityComponent>(plant))
        return;
    const auto identity = simulation::AllocateSimulationIdentity(m_activeRegionLedger);
    if (!identity)
        throw std::length_error("Plant simulation identity exhausted");
    registry.emplace<Components::SimulationIdentityComponent>(plant, *identity);
}

void GameSession::InitializeEnergyFieldState() {
    if (!m_aetherStateEnabled) {
        m_energyFieldState.reset();
        m_scriptState->set_energy_field(nullptr);
        return;
    }
    //  ( -8): TWO channels from day one — channel 0 =
    // energy, channel 1 = Lumin/Umbra polarity — so the aether_state:v1:
    // sub-hash covers polarity from its first activation and never needs a v2
    // for it. Emitters address channels as data (FieldEmitterComponent.channel).
    m_energyFieldState = std::make_unique<luminumbra::fields::EnergyFieldState>(/*channels=*/2);
    m_scriptState->set_energy_field(m_energyFieldState.get());
    LUMINUMBRA_CORE_INFO("Energy field state layer initialized (sim.aether_state ON, 2 channels).");
}

std::string GameSession::ComputeAetherStateSubHash() const {
    if (!m_energyFieldState) {
        return {};
    }
    if (m_activeRegionsEnabled) {
        const auto pending =
            Persistence::SimulationPendingState::capture_energy(m_energyFieldState.get());
        return AuthorityHashState::EnergyHash(*m_energyFieldState,
                                              pending.deposits.empty() ? std::string{}
                                                                       : pending.deposit_bytes());
    }
    const std::string bytes = m_energyFieldState->CanonicalBytes();
    if (bytes.empty()) {
        return {}; // all-zero == absent (the scent/plant empty-neutral contract)
    }
    return Persistence::StableChecksum(bytes);
}

std::string GameSession::ComputePlantSubHash() const {
    return luminumbra::foliage::PlantProjection(
        m_registry, m_activeRegionLedger.next_persistent_id(), m_simulationSchedule->plant_hash);
}

} // namespace Luminumbra::world

bool luminumbra::ai::ScentField::SessionCellAllowed(int x, int z) const {
    return m_admissionSession->ScentCellDue(x, z);
}

namespace Luminumbra::world {
void GameSession::ConfigureOwnerContinuation(const std::vector<World::PlayerAvatar>& avatars,
                                             std::uint32_t expected_count,
                                             bool moving_anchor,
                                             bool water_smoke) {
    m_ownerAvatarSources = &avatars;
    m_ownerRosterCount = expected_count;
    m_ownerMovingAnchor = moving_anchor;
    m_ownerWaterSmoke = water_smoke;
}

void GameSession::SetOwnerContinuationSimulationAnchors(std::span<const Vec3> anchors) {
    if (!m_continuationOptions.owner_continuation || !m_activeRegionsEnabled) {
        return;
    }
    if (!m_replicatedSimulationAnchors ||
        anchors.size() > m_replicatedSimulationAnchors->capacity()) {
        throw std::logic_error("Reserve replicated anchors before supplying simulation anchors");
    }
    m_replicatedSimulationAnchors->assign(anchors.begin(), anchors.end());
}

void GameSession::SetOwnerContinuationAnchor(const Vec3& origin,
                                             const Vec3& anchor,
                                             std::uint64_t tick) {
    m_ownerOrigin = origin;
    m_ownerAnchor = anchor;
    m_ownerStreamTick = tick;
    m_ownerAnchorSet = true;
}

const Persistence::OwnerContinuation* GameSession::RestoredOwnerContinuation() const {
    return m_restoredOwnerContinuation.get();
}

std::string GameSession::BodyContinuationIdentity() const {
    const auto& plan = m_continuationOptions.body_plan;
    if (!plan || !plan->profile)
        return {};
    return EffectiveIdentityValues().ComputeBodyIdentity(
        {World::PhysicsOwnerState::ControllerVersion(true),
         plan->policy_epoch,
         plan->profile->authority_sha256,
         plan->profile->rig_authority,
         plan->item_digest,
         body::ContinuationModuleDigest(*plan)});
}

bool GameSession::StageBodyOwners(Systems::PhysicsSystem& physics,
                                  const Persistence::OwnerContinuation& record,
                                  const body::ContinuationPlan& plan,
                                  const std::string& identity,
                                  const GroundObjectStore& ground,
                                  body::RestoredBodies& scratch,
                                  std::string& error,
                                  bool joining) {
    error = "Invalid biped owner group.";
    const std::size_t local = plan.player.valid() ? 1 : 0;
    const auto& player = record.player;
    if (player.has_value() != (local != 0) || record.avatars.size() != plan.avatars.size() ||
        record.avatars.size() + local > body::kViewOwnerBudget)
        return false;
    Systems::PhysicsSystem::OwnerContinuation owners(physics);
    std::vector<body::BodyContinuation> group(record.avatars.size() + local);
    if (player && !owners.restore_player_owner(player->state, group.front()))
        return false;
    for (std::size_t i = 0; i < record.avatars.size(); ++i)
        if (!owners.restore_avatar_owner(record.avatars[i].physics, group[i + local]))
            return false;
    return body::RestoreContinuations(
        plan, group, record.simulation_tick, identity, ground, scratch, error, joining);
}

bool GameSession::CaptureOwnerContinuation(std::string& bytes, std::string* refusal) const {
    const auto refuse = [refusal](std::string_view reason) {
        if (refusal)
            *refusal = reason;
        return false;
    };
    if (!HandsSettled())
        return refuse("item transfers are still pending");
    if (!m_worldUsable || !m_physicsSystem)
        return refuse("missing physics system");
    Persistence::OwnerContinuation record;
    if (!m_worldSystem ||
        !m_worldSystem->capture_resident_chunk_ids(record.resident_chunks,
                                                   Persistence::kOwnerContinuationResidentChunks)) {
        return refuse("cannot capture the resident chunk list");
    }
    for (const auto id : record.resident_chunks) {
        const auto chunk = m_worldSystem->find_streamed_chunk(Chunk::decode_id(id));
        if (!chunk || !CompleteContinuationChunk(*chunk)) {
            return refuse("missing or partial resident chunk");
        }
    }
    if (!m_activeRegionsEnabled && !m_weatherSchedule) {
        if (!m_weatherSystem || !m_windFieldSystem || !m_aetherFieldSystem ||
            m_weatherSystem->last_tick() != GetSimulationTickCount() ||
            m_windFieldSystem->last_tick() != GetSimulationTickCount() ||
            m_aetherFieldSystem->last_tick() != GetSimulationTickCount()) {
            return refuse("ambient fields have not reached the simulation tick");
        }
        record.ambient.emplace();
        if (!m_weatherSystem->CaptureContinuation(*m_windFieldSystem, *record.ambient)) {
            return refuse("cannot capture ambient weather and wind");
        }
    }
    record.world_seed = m_numericSeed;
    // Owner v1 stores the original 16-byte preset hash. The ledger carries
    // the independently checked creature content identity.
    record.preset_identity = m_presetContentHash.substr(0, 16);
    record.simulation_tick = GetSimulationTickCount();
    record.stream_tick = m_ownerStreamTick;
    record.origin = m_ownerAnchorSet ? m_ownerOrigin : m_metadata.spawnPoint;
    record.anchor = m_ownerAnchorSet ? m_ownerAnchor : m_metadata.spawnPoint;
    record.moving_anchor = m_ownerMovingAnchor;
    record.water_smoke = m_ownerWaterSmoke;
    const auto& plan = m_continuationOptions.body_plan;
    if (plan) {
        const bool has_player = plan->player.valid();
        const auto* local = has_player ? m_bodyRoster.Find(plan->player) : nullptr;
        const std::size_t owners = plan->avatars.size() + (has_player ? 1 : 0);
        if (!m_continuationOptions.owner_continuation || !IsSimulationTickBoundary() ||
            (has_player && !local) || m_physicsSystem->has_player_controller() ||
            m_physicsSystem->avatar_character_slot_count() || owners > body::kViewOwnerBudget ||
            m_bodyRoster.size() != owners ||
            (m_ownerRosterCount && *m_ownerRosterCount != plan->avatars.size()) ||
            (m_ownerAvatarSources && m_ownerAvatarSources->size() != plan->avatars.size()))
            return refuse("body roster or controllers do not match the owner plan");
        if (m_bodyCustody.size() > m_bodyRoster.size())
            return refuse("more grips than body owners");
        std::set<std::uint64_t> retained;
        for (const auto& held : m_bodyCustody) {
            if (held.retained && (held.retained->id >= m_activeRegionLedger.next_persistent_id() ||
                                  !retained.insert(held.retained->id).second))
                return refuse("unallocated or duplicate held item");
        }
        if (!retained.empty()) {
            const auto identities =
                m_registry.view<const Components::SimulationIdentityComponent>();
            for (const auto entity : identities)
                if (retained.contains(
                        identities.get<const Components::SimulationIdentityComponent>(entity).id))
                    return refuse("held item identity also belongs to a live entity");
        }
        for (const auto& participant : m_bodyParticipants)
            if (participant.entity != entt::null || participant.slot != body::kNoHostSlot ||
                !m_bodyRoster.Find(participant.key))
                return refuse("unbound or externally controlled body participant");
        if (local) {
            record.player.emplace();
            record.player->anchor = World::ProjectBodyAvatar(0, local->ledger.state()).position;
            if (!CapturePlayerOwner(record.player->state))
                return refuse("cannot capture the local player controller");
        }
        for (std::size_t i = 0; i < plan->avatars.size(); ++i) {
            const auto* avatar = m_bodyRoster.Find(plan->avatars[i]);
            if (!avatar)
                return refuse("missing avatar body");
            const auto projected = m_ownerAvatarSources
                                       ? (*m_ownerAvatarSources)[i]
                                       : World::ProjectBodyAvatar(static_cast<std::uint32_t>(i),
                                                                  avatar->ledger.state());
            if (!CaptureAvatarOwner(projected, i, record.avatars.emplace_back()))
                return refuse("cannot capture an avatar controller");
        }
        body::RestoredBodies scratch;
        std::string error;
        if (!StageBodyOwners(*m_physicsSystem,
                             record,
                             *plan,
                             BodyContinuationIdentity(),
                             m_groundObjects,
                             scratch,
                             error,
                             false))
            return refuse(error);
        if (scratch.custody.size() != m_bodyCustody.size())
            return refuse("restored grips differ from live custody");
    } else {
        if (!m_bodyRoster.empty())
            return refuse("body roster has no continuation plan");
        const auto roster_size = m_ownerAvatarSources ? m_ownerAvatarSources->size() : 0;
        if (m_physicsSystem->avatar_character_slot_count() != roster_size) {
            return refuse("avatar controllers do not match the live roster");
        }
        if (m_ownerAvatarSources) {
            if (m_ownerAvatarSources->size() > Systems::PhysicsSystem::kMaxRestoredAvatars ||
                (m_ownerRosterCount && m_ownerAvatarSources->size() != *m_ownerRosterCount)) {
                return refuse("invalid avatar roster size");
            }
            for (std::size_t i = 0; i < m_ownerAvatarSources->size(); ++i) {
                World::PlayerAvatarOwnerState avatar;
                if (!CaptureAvatarOwner((*m_ownerAvatarSources)[i], i, avatar)) {
                    return refuse("cannot capture an avatar controller");
                }
                record.avatars.push_back(avatar);
            }
        } else if (m_restoredOwnerContinuation) {
            // Unbound callers must bind their live projections before saving moving owners.
            if (!m_restoredOwnerContinuation->avatars.empty()) {
                return refuse("restored avatars have no live binding");
            }
        }
    }
    Systems::PhysicsSystem::BodySetState body_set;
    if (!m_physicsSystem->capture_body_owners(body_set) ||
        !m_physicsSystem->capture_simulation_terrain(record.simulation_terrain)) {
        return refuse("cannot capture physics bodies or terrain");
    }
    record.slot_count = body_set.slot_count;
    record.free_slots = std::move(body_set.free_slots);
    record.bodies.reserve(body_set.owners.size());
    for (const auto& state : body_set.owners) {
        // Body scalar v2 stores the exact BodyID at byte 8 in both precision variants.
        std::uint32_t id = 0;
        for (unsigned i = 0; i < 4; ++i) {
            id |= static_cast<std::uint32_t>(state.bytes[8 + i]) << (8 * i);
        }
        record.bodies.push_back({.owner_id = id,
                                 .anchor = m_physicsSystem->get_body_position(JPH::BodyID(id)),
                                 .state = state});
    }
    std::sort(record.bodies.begin(), record.bodies.end(), [](const auto& left, const auto& right) {
        return left.owner_id < right.owner_id;
    });
    if (!record.avatars.empty()) {
        record.anchor = record.avatars.front().avatar.position;
    }
    if (m_physicsSystem->has_player_controller()) {
        record.player.emplace();
        record.player->anchor = m_physicsSystem->get_player_position();
        if (!CapturePlayerOwner(record.player->state)) {
            return refuse("cannot capture the local player controller");
        }
    }
    if (!m_worldSystem) {
        return refuse("missing world system");
    }
    std::vector<std::pair<ChunkID, JPH::BodyID>> terrain;
    if (!m_physicsSystem->capture_chunk_collision_owners(terrain)) {
        return refuse("cannot capture chunk collision owners");
    }
    record.terrain.reserve(terrain.size());
    for (const auto& [chunk_id, body] : terrain) {
        record.terrain.push_back(
            {.chunk_id = chunk_id, .body_id = body.GetIndexAndSequenceNumber()});
    }
    if (!Persistence::EncodeOwnerContinuation(record, bytes))
        return refuse("invalid or oversized owner continuation");
    return true;
}

namespace {

// Forwards the storm quit/reload evidence capture's reads (and its two scenario/test
// writes) to one session. Built from a const session, the mutators refuse.
class GameSessionStormReloadAccess final : public StormReloadAccess {
public:
    explicit GameSessionStormReloadAccess(const GameSession& session)
        : m_session(session) {}
    explicit GameSessionStormReloadAccess(GameSession& session)
        : m_session(session)
        , m_mutable(&session) {}

    const std::string& WorldOpenError() const override {
        return m_session.GetWorldOpenError();
    }
    const FieldPageState& Fields() const override {
        return m_session.GetFieldPages();
    }
    const WorldMetadata& Metadata() const override {
        return m_session.GetMetadata();
    }
    const Vec3& AmbientAnchor() const override {
        return m_session.GetAmbientFieldAnchor();
    }
    std::uint64_t SimulationTickCount() const override {
        return m_session.GetSimulationTickCount();
    }
    const std::string& PresetContentHash() const override {
        return m_session.PresetContentHash();
    }
    std::string SystemConfigIdentity() const override {
        return m_session.SystemConfigIdentity();
    }

    Vec2 SampleGroundWind(const Vec3& position) const override {
        return m_session.SampleRegionalWind(position, Systems::WindLayer::Ground);
    }
    Systems::WeatherSample SampleWeather(const Vec3& position) const override {
        return m_session.SampleRegionalWeather(position);
    }
    float SampleAether(const Vec3& position) const override {
        return m_session.SampleRegionalAether(position);
    }

    std::string RegionalWindSubHash() const override {
        return m_session.ComputeRegionalWindSubHash();
    }
    std::string RegionalWeatherSubHash() const override {
        return m_session.ComputeRegionalWeatherSubHash();
    }
    std::string RegionalAetherSubHash() const override {
        return m_session.ComputeRegionalAetherSubHash();
    }
    std::string AetherStateSubHash() const override {
        return m_session.ComputeAetherStateSubHash();
    }
    std::string WeatherSystemSubHash() const override {
        const auto* weather_system = m_session.GetWeatherSystem();
        return weather_system ? weather_system->ComputeWeatherSubHash() : std::string();
    }

    bool SetWeatherAge(RegionKey owner, std::uint64_t active_age) override {
        if (m_mutable == nullptr) {
            return false;
        }
        return const_cast<FieldPageState&>(m_mutable->GetFieldPages())
            .set_weather_age(owner, active_age);
    }
    bool SaveFullSnapshotTo(const std::filesystem::path& save_dir) override {
        if (m_mutable == nullptr) {
            return RefuseWorldSave("read-only session");
        }
        WorldStateSaveReport report;
        return m_mutable->SaveWorldStateTo(save_dir, &report, /*full_snapshot=*/true) &&
               report.saved;
    }

private:
    const GameSession& m_session;
    GameSession* m_mutable = nullptr;
};

} // namespace

std::unique_ptr<StormReloadAccess> MakeStormReloadAccess(const GameSession& session) {
    return std::make_unique<GameSessionStormReloadAccess>(session);
}

std::unique_ptr<StormReloadAccess> MakeStormReloadAccess(GameSession& session) {
    return std::make_unique<GameSessionStormReloadAccess>(session);
}

} // namespace Luminumbra::world
