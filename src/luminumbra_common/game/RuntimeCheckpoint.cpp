#include "RuntimeCheckpoint.h"
#include "SessionWorld.h"

#include "../ai/CreatureBodyCodec.h"
#include "../ai/CreaturePersistence.h"
#include "../components/CreatureComponents.h"
#include "../components/SimulationIdentityComponent.h"
#include "../containers/ContainerPersistence.h"
#include "../core/ComponentRegistry.h"
#include "../core/IntegerPrimitives.h"
#include "../persistence/DestructionPersistence.h"
#include "../persistence/ExploredAreaPersistence.h"
#include "../persistence/PlantPersistence.h"
#include "../persistence/SavedInputLimits.h"
#include "../persistence/SavedJsonAdmission.h"
#include "../persistence/SimulationPendingState.h"
#include "../persistence/TraceFieldPersistence.h"
#include "../replay/ReplayStream.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "../systems/WaterSystem.h"
#include "../systems/WeatherSystem.h"
#include "../world/AuthorityHashState.h"
#include "../world/MarchingCubes.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

namespace Luminumbra::world {
namespace {
namespace P = Persistence;
namespace fs = std::filesystem;
using Service = P::WorldSaveService;
using Clock = std::chrono::steady_clock;
using Pending = P::SimulationPendingState;
using Limits = RuntimeCheckpointLimits;

constexpr std::string_view kMagic = "LUMRCP";
constexpr std::size_t kMaxAnchors = Systems::PhysicsSystem::kSimulationOwnerBudget;
constexpr std::size_t kMaxObservers = 65536;
constexpr std::size_t kMaxInputs = 5u * 1024u * 1024u;
constexpr std::size_t kMaxModules = 64;

void RequireCheckpoint(bool ok, std::string_view message) {
    if (!ok)
        throw std::runtime_error(std::string(message));
}

struct CheckpointTimer {
    RuntimeCheckpointReport& report;
    Clock::time_point start = Clock::now();
    ~CheckpointTimer() {
        report.elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
    }
};

std::uint64_t CheckpointDigest(std::string_view bytes) {
    return Core::Fnv1a64(bytes.data(), bytes.size(), Core::kFnv1a64StandardBasis);
}

class CheckpointWriter {
public:
    explicit CheckpointWriter(std::size_t limit)
        : m_limit(limit) {}

    void append(std::string_view bytes) {
        RequireCheckpoint(bytes.size() <= m_limit - m_bytes.size(), "Checkpoint transfer limit");
        m_bytes.append(bytes);
    }

    void number(std::uint64_t value, unsigned width = 8) {
        std::array<char, 8> buffer{};
        for (unsigned i = 0; i < width; ++i)
            buffer[i] = static_cast<char>((value >> (8 * i)) & 255);
        append({buffer.data(), width});
    }

    void field(std::string_view bytes) {
        number(bytes.size(), 4);
        append(bytes);
    }

    void position(const Vec3& value) {
        RequireCheckpoint(ActiveRegionLedger::valid_anchor(value), "Invalid checkpoint position");
        for (float axis : {value.x, value.y, value.z})
            number(std::bit_cast<std::uint32_t>(axis), 4);
    }

    std::string finish(bool seal = false) {
        if (seal)
            number(CheckpointDigest(m_bytes));
        return std::move(m_bytes);
    }

private:
    std::size_t m_limit;
    std::string m_bytes;
};

class CheckpointReader {
public:
    explicit CheckpointReader(std::string_view bytes)
        : m_remaining(bytes) {}

    std::string_view take(std::size_t count) {
        RequireCheckpoint(count <= m_remaining.size(), "Truncated runtime checkpoint");
        const auto result = m_remaining.substr(0, count);
        m_remaining.remove_prefix(count);
        return result;
    }

    std::uint64_t number(unsigned width = 8) {
        std::uint64_t value = 0;
        unsigned shift = 0;
        for (const char byte : take(width)) {
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(byte)) << shift;
            shift += 8;
        }
        return value;
    }

    std::size_t count(std::size_t maximum) {
        const auto result = static_cast<std::size_t>(number(4));
        RequireCheckpoint(result <= maximum, "Checkpoint count or field limit");
        return result;
    }

    std::string_view field(std::size_t maximum) {
        return take(count(maximum));
    }

    bool flag() {
        const auto value = number(1);
        RequireCheckpoint(value <= 1, "Invalid checkpoint flag");
        return value != 0;
    }

    Vec3 position() {
        const auto axis = [this] {
            return std::bit_cast<float>(static_cast<std::uint32_t>(number(4)));
        };
        const Vec3 value{axis(), axis(), axis()};
        RequireCheckpoint(ActiveRegionLedger::valid_anchor(value), "Invalid checkpoint position");
        return value;
    }

    [[nodiscard]] bool empty() const {
        return m_remaining.empty();
    }

    void end() const {
        RequireCheckpoint(m_remaining.empty(), "Trailing runtime checkpoint data");
    }

private:
    std::string_view m_remaining;
};

constexpr std::size_t kMaxListedComponents = 8;

constexpr std::string_view kGameTablesPrefix = "game-tables:";

// The tables that every peer shares, as one field of the configuration; empty without any.
std::string GameTablesField(const GameSession& session) {
    const auto digest = session.GameTablesDigest();
    if (digest == 0)
        return {};
    constexpr char kHex[] = "0123456789abcdef";
    std::string text(kGameTablesPrefix);
    for (int shift = 60; shift >= 0; shift -= 4)
        text.push_back(kHex[(digest >> shift) & 0xf]);
    return text;
}

// The lines of ComponentRegistry::Schema by id, such as "version 1, optional". A peer's text
// ends up in a message, so anything but the exact form is refused.
std::optional<std::map<std::string, std::string, std::less<>>>
ReadComponentSchema(std::string_view schema) {
    std::map<std::string, std::string, std::less<>> result;
    while (!schema.empty()) {
        const auto line = schema.substr(0, schema.find('\n'));
        if (line.size() == schema.size())
            return std::nullopt;
        schema.remove_prefix(line.size() + 1);
        const auto at = line.find('@');
        const auto space = line.find(' ');
        if (at == std::string_view::npos || space == std::string_view::npos || space < at)
            return std::nullopt;
        const auto id = line.substr(0, at);
        const auto version = line.substr(at + 1, space - at - 1);
        const auto need = line.substr(space + 1);
        if (id.empty() || id.size() > ComponentCodec::kMaxIdBytes || version.empty() ||
            version.size() > 10 || (need != "required" && need != "optional") ||
            id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_.:-") !=
                std::string_view::npos ||
            version.find_first_not_of("0123456789") != std::string_view::npos ||
            result.size() == ComponentRegistry::kMaxComponents)
            return std::nullopt;
        if (!result.emplace(id, "version " + std::string(version) + ", " + std::string(need))
                 .second)
            return std::nullopt;
    }
    return result;
}

// This ordered inventory is part of the version. Paths are local constants.
// Empty optional members are framed too, so a failed owner cannot shift slots.
struct CheckpointMembers {
    std::string metadata, ledger, plants, creatures, ground, fields, energy, pending, containers,
        traces, explored;
};
struct CheckpointMemberSlot {
    const char* path;
    std::string CheckpointMembers::*value;
    std::size_t limit;
    bool mandatory = false;
};
constexpr CheckpointMemberSlot kMembers[] = {
    {"world_info.json", &CheckpointMembers::metadata, P::SavedInputLimits::kMetadataBytes, true},
    {"chunks/region/active-regions.arl",
     &CheckpointMembers::ledger,
     ActiveRegionLedger::kMaxFileBytes,
     true},
    {Service::kPlantPath, &CheckpointMembers::plants, P::SavedInputLimits::kPlantFileBytes, true},
    {luminumbra::ai::kCreaturePath,
     &CheckpointMembers::creatures,
     luminumbra::ai::kMaxStampedCreatureBytes + luminumbra::ai::kMaxCreatureBodyTotalBytes},
    {GroundObjectStore::kRelativePath,
     &CheckpointMembers::ground,
     GroundObjectStore::kMaxFileBytes},
    {FieldPageState::kRelativePath, &CheckpointMembers::fields, FieldPageState::kMaxFileBytes},
    {"aether_state.efs", &CheckpointMembers::energy, luminumbra::fields::kEnergyWriteRecordBytes},
    {Pending::kMember, &CheckpointMembers::pending, Pending::kMaxFileBytes},
    {Containers::kContainerStatePath,
     &CheckpointMembers::containers,
     Containers::kMaxPersistedBytes},
    {P::kTraceFieldStatePath, &CheckpointMembers::traces, P::kMaxTraceFieldBytes},
    {P::kExploredAreaPath, &CheckpointMembers::explored, P::kMaxExploredAreaBytes}};

void CaptureCheckpointEntities(GameSession& host,
                               CheckpointMembers& members,
                               CheckpointWriter& frames) {
    const auto& registry = std::as_const(host).GetRegistry();
    const auto& ledger = host.GetActiveRegionLedger();
    const auto& ground = host.GetGroundObjects();
    Ecs::EntityRegistrySnapshot plants;
    std::string error;
    if (!luminumbra::foliage::BuildPlantEntitySnapshot(registry, plants, error) ||
        !luminumbra::foliage::ValidatePlantEntitySnapshot(plants, ledger, ground, error) ||
        !Service::prepare_plant_entities(plants, members.plants))
        throw std::runtime_error("Checkpoint plant capture refused");
    const auto creatures = luminumbra::ai::BuildCreatureSnapshot(registry, {.bodies = true});
    if (!luminumbra::ai::ValidateCreatureSnapshot(creatures, ledger, ground, plants, error))
        throw std::runtime_error(error);
    if (!creatures.entities.empty())
        members.creatures = luminumbra::ai::SerializeCreatureSnapshot(creatures);
    const auto containers = Containers::BuildContainerSnapshot(registry);
    const auto refusal =
        P::ValidateContainerIdentities(containers, ledger, ground, plants, creatures);
    RequireCheckpoint(refusal.empty(), refusal);
    members.containers = Containers::SerializeContainerSnapshot(containers);
    // Save games expect placement to supply the access frame. A continuing
    // simulation already has one and may have clients tracking its revision.
    frames.number(containers.containers.size(), 4);
    for (const auto& record : containers.containers) {
        frames.number(record.id);
        const auto& state = record.state;
        for (const auto axis : {state.access_x_mm, state.access_y_mm, state.access_z_mm})
            frames.number(std::bit_cast<std::uint64_t>(axis));
        frames.number(state.revision, 4);
    }

    // Runtime-only entities have no approved reconstruction. A partial roster
    // could match the world hash while losing a participant on the following tick.
    const auto destructibles = registry.view<const Components::DestructibleComponent>();
    for (const auto entity : destructibles) {
        const auto& object = destructibles.get<const Components::DestructibleComponent>(entity);
        for (const auto& fragment : object.fragments)
            RequireCheckpoint(fragment.state !=
                                  static_cast<std::uint8_t>(Components::FragmentState::Free),
                              "In-flight debris has no exact continuation");
    }
    using Plant = Components::PlantTag;
    using Creature = Components::CreatureComponent;
    using Container = Containers::ContainerComponent;
    using Destructible = Components::DestructibleComponent;
    for (const auto entity : registry.view<const Plant>())
        RequireCheckpoint(!registry.any_of<Creature, Container, Destructible>(entity),
                          "Ambiguous plant ownership");
    for (const auto entity : registry.view<const Creature>())
        RequireCheckpoint(!registry.any_of<Container, Destructible>(entity),
                          "Ambiguous creature ownership");
    for (const auto entity : registry.view<const Container>())
        RequireCheckpoint(!registry.all_of<Destructible>(entity), "Ambiguous container ownership");
    const auto expected = plants.entities.size() + creatures.entities.size() +
                          containers.containers.size() + destructibles.size();
    RequireCheckpoint(registry.storage<entt::entity>()->free_list() == expected,
                      "Unsupported checkpoint entity owner");
}

void RestoreContainerFrames(CheckpointReader& frames, entt::registry& registry) {
    const auto count = frames.count(Containers::kMaxPersistedContainers);
    const auto view =
        registry
            .view<Containers::ContainerComponent, const Components::SimulationIdentityComponent>();
    std::map<std::uint64_t, entt::entity> roster;
    for (const auto entity : view)
        roster.emplace(view.get<const Components::SimulationIdentityComponent>(entity).id, entity);
    RequireCheckpoint(count == roster.size(), "Checkpoint container roster mismatch");
    for (const auto& [id, entity] : roster) {
        RequireCheckpoint(frames.number() == id, "Checkpoint container frame mismatch");
        auto& state = registry.get<Containers::ContainerComponent>(entity);
        state.access_x_mm = std::bit_cast<std::int64_t>(frames.number());
        state.access_y_mm = std::bit_cast<std::int64_t>(frames.number());
        state.access_z_mm = std::bit_cast<std::int64_t>(frames.number());
        state.revision = static_cast<std::uint32_t>(frames.number(4));
    }
}

// The trace observer uses transient registry handles. Transfer its previous
// observations by durable identity so handle allocation order is immaterial.
struct CheckpointTraceOwners {
    std::map<std::uint64_t, std::uint64_t> fires, caught;

    explicit CheckpointTraceOwners(const entt::registry& registry) {
        const auto plants = registry.view<const Components::PlantTag,
                                          const Components::CombustibleComponent,
                                          const Components::SimulationIdentityComponent>();
        for (const auto entity : plants)
            fires.emplace(plants.get<const Components::SimulationIdentityComponent>(entity).id,
                          entt::to_integral(entity));
        const auto creatures = registry.view<const Components::CreatureRegionComponent>();
        for (const auto entity : creatures)
            caught.emplace(
                creatures.get<const Components::CreatureRegionComponent>(entity).persistent_id,
                entt::to_integral(entity));
    }
};

void WriteTraceHistory(CheckpointWriter& inputs,
                       const entt::registry& registry,
                       const std::map<std::uint64_t, std::uint8_t>& fires,
                       const std::set<std::uint64_t>& caught) {
    RequireCheckpoint(fires.size() <= kMaxObservers && caught.size() <= kMaxObservers,
                      "Checkpoint trace history limit");
    inputs.number(fires.size(), 4);
    inputs.number(caught.size(), 4);
    if (fires.empty() && caught.empty())
        return;
    const CheckpointTraceOwners owners(registry);
    std::size_t written = 0;
    for (const auto& [id, entity] : owners.fires) {
        if (const auto found = fires.find(entity); found != fires.end()) {
            inputs.number(id);
            inputs.number(found->second, 1);
            ++written;
        }
    }
    for (const auto& [id, entity] : owners.caught) {
        if (caught.contains(entity)) {
            inputs.number(id);
            ++written;
        }
    }
    RequireCheckpoint(written == fires.size() + caught.size(), "Unregistered trace owner");
}

// Copy only settled codec inputs. No worker, physics, observer or renderer
// binding from the host may escape the boundary.
std::shared_ptr<Chunk> FreezeCheckpointChunk(const Chunk& source) {
    const auto state = source.get_state();
    RequireCheckpoint(
        (state == ChunkState::Idle || state == ChunkState::Ready) &&
            !source.is_water_state_dirty() && !source.has_pending_water_retirement() &&
            source.pending_lod.load() == -1 && !source.pending_mesh_ready.load() &&
            !source.pending_mesh_failed.load() && !source.pending_generation_ready.load() &&
            !source.pending_promotion_ready.load() && source.pending_mesh_vertices.empty() &&
            source.pending_mesh_indices.empty() && source.pending_water_mesh_vertices.empty() &&
            source.pending_water_mesh_indices.empty(),
        "Unsettled checkpoint chunk");
    auto copy = std::make_shared<Chunk>(source.get_coords());
    copy->set_state(state);
    copy->sdf_data = source.sdf_data;
    copy->heightmap_data = source.heightmap_data;
    copy->material_data = source.material_data;
    copy->mesh_vertices = source.mesh_vertices;
    copy->mesh_indices = source.mesh_indices;
    copy->water_mesh_vertices = source.water_mesh_vertices;
    copy->water_mesh_indices = source.water_mesh_indices;
    copy->has_collision.store(source.has_collision.load());
    copy->current_lod.store(source.current_lod.load());
    copy->mesh_version.store(source.mesh_version.load());
    copy->water_mesh_version.store(source.water_mesh_version.load());
    copy->water_level_data = source.water_level_data;
    copy->water_flow_data = source.water_flow_data;
    copy->water_sim_terrain_height = source.water_sim_terrain_height;
    copy->water_depth_mm = source.water_depth_mm;
    copy->water_bed_mm = source.water_bed_mm;
    copy->water_edge_flux = source.water_edge_flux;
    copy->has_water_sim.store(source.has_water_sim.load());
    copy->water_mesh_generated.store(source.water_mesh_generated.load());
    copy->current_water_resolution.store(source.current_water_resolution.load());
    copy->is_water_sleeping.store(source.is_water_sleeping.load());
    copy->max_water_delta_last_tick = source.max_water_delta_last_tick;
    copy->ticks_below_threshold = source.ticks_below_threshold;
    copy->water_mesh_dirty_ticks = source.water_mesh_dirty_ticks;
    if (source.has_terrain_authority())
        copy->mark_sdf_loaded_or_edited();
    if (source.has_water_authority())
        copy->set_water_authority();
    RequireCheckpoint(P::HasValidWaterPersistenceState(*copy), "Invalid checkpoint water");
    return copy;
}

using CheckpointChunks = std::map<ChunkID, std::shared_ptr<Chunk>>;
} // namespace

struct RuntimeCheckpoint::FrozenRuntime {
    Limits limits;
    std::uint64_t tick = 0, cursor = 0;
    std::size_t captured_bytes = 0;
    std::string config, inputs;
    CheckpointMembers members;
    P::AuthorityRuntimeHashes runtime;
    CheckpointChunks chunks;
    std::vector<ChunkID> residents;
    std::map<ChunkID, std::vector<float>> rest_levels;
    std::vector<std::pair<ModuleSlot, std::string>> modules;
    // Unset without registered components, which adds no bytes to the transfer.
    std::optional<std::string> components;
    std::vector<IVec3> cold;
    fs::path directory;
    bool indexed = false;
    std::uint64_t revision = 0;
    std::map<RegionKey, std::optional<std::uint64_t>> regions;
};

RuntimeCheckpoint::RuntimeCheckpoint()
    : m_frozen(std::make_unique<FrozenRuntime>()) {}
RuntimeCheckpoint::~RuntimeCheckpoint() = default;

std::string RuntimeCheckpoint::Configuration(const GameSession& session,
                                             const Net::SessionProtocol& build) {
    auto boot =
        Replay::CaptureReplayBoot(session, session.m_numericSeed, session.GetRenderCalendar());
    boot.seed_conversion_version = session.m_metadata.seedConversionVersion;
    boot.parked_bytes_limit = session.m_parkedBytesLimit;
    boot.moving_anchor = session.m_ownerMovingAnchor;
    boot.water_smoke = session.m_ownerWaterSmoke;
    std::vector<std::uint8_t> descriptor;
    std::string error;
    if (!EncodeAuthorityBootDescriptor(boot, descriptor, error))
        throw std::runtime_error(error);
    CheckpointWriter config(64 * 1024);
    // The same rule as server discovery: another patch version may restore this world.
    const auto line = Net::EngineLineOf(build);
    config.number(line.major, 2);
    config.number(line.minor, 2);
    config.field({reinterpret_cast<const char*>(descriptor.data()), descriptor.size()});
    config.field(session.PresetContentHash());
    config.field(P::StableChecksum(session.m_savedPresetJson));
    config.field(session.BodyContinuationIdentity());
    config.field(session.m_weatherSchedule ? session.m_weatherSchedule->canonical_bytes() : "");
    config.number(session.m_simulatedTracesEnabled, 1);
    config.number(Service::kTerrainGenerationRevision, 4);
    config.number(World::MarchingCubes::kTerrainMesherRevision, 4);
    config.number(World::PhysicsOwnerState::ControllerVersion(
                      session.m_continuationOptions.body_plan != nullptr),
                  4);
    config.number(static_cast<std::uint32_t>(session.m_waterSystem->sim_resolution()), 4);
    config.number(session.SimulationHostIntegrationEnabled(), 1);
    // Only a world with kit rocks adds a value, so every other fingerprint stays the same.
    if (const auto rocks = session.RockKitDigest(); rocks != 0)
        config.number(rocks, 8);
    config.number(session.m_authorityProfile.elapsed_consumers, 1);
    config.number(std::bit_cast<std::uint64_t>(session.GetSimulationClock().tick_rate_hz()));
    // Last, so that a receiver can tell a component difference from any other.
    if (const auto components = session.RegisteredComponents().Schema(); !components.empty())
        config.field(components);
    // After the components, and only with a table, so that a session without one is unchanged.
    if (const auto tables = GameTablesField(session); !tables.empty())
        config.field(tables);
    return config.finish();
}

std::string RuntimeCheckpoint::Configuration(const GameSession& session) {
    return Configuration(session, Net::CurrentSessionProtocol());
}

std::string RuntimeCheckpoint::ConfigurationRefusal(std::string_view theirs,
                                                    const GameSession& session) {
    const auto ours = Configuration(session);
    if (theirs == ours)
        return {};
    const std::string generic = "Incompatible checkpoint configuration or content";
    const auto own_schema = session.RegisteredComponents().Schema();
    const auto own_tables = GameTablesField(session);
    const auto tail = (own_schema.empty() ? 0 : 4 + own_schema.size()) +
                      (own_tables.empty() ? 0 : 4 + own_tables.size());
    const auto base = ours.size() - tail;
    if (theirs.substr(0, base) != std::string_view(ours).substr(0, base))
        return generic;
    // Both sides agree on everything else, so the components or the game tables are what differs.
    std::string_view schema, tables;
    if (theirs.size() > base) {
        CheckpointReader rest(theirs.substr(base));
        auto first = rest.field(64 * 1024);
        // The components come first, and only a sender with components writes them.
        if (first.substr(0, kGameTablesPrefix.size()) == kGameTablesPrefix) {
            tables = first;
        } else {
            schema = first;
            if (!rest.empty())
                tables = rest.field(64 * 1024);
        }
        rest.end();
    }
    const auto sent = ReadComponentSchema(schema);
    const auto own = ReadComponentSchema(own_schema);
    if (!sent || !own)
        return generic;
    std::string text;
    std::size_t listed = 0;
    const auto list = [&](std::string_view id, const std::string& reason) {
        if (++listed <= kMaxListedComponents)
            text += std::string(listed == 1 ? "Checkpoint components differ: " : ", ") + "'" +
                    std::string(id) + "' " + reason;
    };
    for (const auto& [id, kind] : *sent) {
        const auto found = own->find(id);
        if (found == own->end())
            list(id, "(" + kind + ") is not registered here");
        else if (found->second != kind)
            list(id, "is " + kind + " in the checkpoint and " + found->second + " here");
    }
    for (const auto& [id, kind] : *own) {
        if (!sent->contains(id))
            list(id, "(" + kind + ") is not in the checkpoint");
    }
    if (listed > kMaxListedComponents)
        text += " and " + std::to_string(listed - kMaxListedComponents) + " more";
    if (tables != own_tables) {
        const auto shown = [](std::string_view field) {
            return field.empty() ? std::string("none")
                                 : std::string(field.substr(kGameTablesPrefix.size()));
        };
        if (!text.empty())
            text += "; ";
        text += "Game data tables differ (the race bodies in data/common/game/races.json): " +
                shown(tables) + " in the checkpoint and " + shown(own_tables) + " here";
    }
    return text.empty() ? generic : text;
}

std::uint64_t RuntimeCheckpoint::Fingerprint(const GameSession& session) {
    return Fingerprint(session, Net::CurrentSessionProtocol());
}

std::uint64_t RuntimeCheckpoint::Fingerprint(const GameSession& session,
                                             const Net::SessionProtocol& build) {
    std::vector<std::string> ignored;
    std::string text = Configuration(session, build);
    for (const auto& slot : Modules(session, ignored))
        text +=
            slot.owner + '\n' + std::to_string(slot.codec.version) + '\n' + slot.schedule + '\n';
    return CheckpointDigest(text);
}

std::unique_ptr<RuntimeCheckpoint>
RuntimeCheckpoint::Capture(GameSession& host, RuntimeCheckpointReport& report, Limits limits) {
    report = {};
    const CheckpointTimer timer{report};
    try {
        RequireCheckpoint(Boundary(host), "Checkpoint requires a settled regional tick boundary");
        RequireCheckpoint(host.PlantCollisionsSettled(), "Checkpoint awaits plant publication");
        RequireCheckpoint(host.m_activeRegionLedger.header_tick() == host.GetSimulationTickCount(),
                          "Checkpoint ledger clock mismatch");
        RequireCheckpoint(limits.bytes <= Limits::kMaxBytes && limits.chunks <= Limits::kMaxChunks,
                          "Invalid checkpoint limits");
        const auto charge = [&](std::size_t bytes) {
            RequireCheckpoint(bytes <= limits.bytes - report.captured_bytes,
                              "Checkpoint byte limit");
            report.captured_bytes += bytes;
            RequireCheckpoint(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  Clock::now() - timer.start) < limits.capture_time,
                              "Checkpoint capture deadline");
        };
        charge(0);
        auto checkpoint = std::unique_ptr<RuntimeCheckpoint>(new RuntimeCheckpoint);
        auto& state = *checkpoint->m_frozen;
        state.limits = limits;
        state.tick = host.GetSimulationTickCount();
        report.tick = state.tick;
        state.config = Configuration(host);
        charge(state.config.size());
        const auto& world = *host.m_worldSystem;
        const auto cursor = world.CheckedWaterSimWindowCursor(host.m_waterSystem.get());
        if (!cursor.has_value())
            throw std::runtime_error("Checkpoint water cursor missing");
        state.cursor = cursor.value();
        RequireCheckpoint(world.capture_resident_chunk_ids(state.residents, limits.chunks),
                          "Checkpoint resident limit");
        RequireCheckpoint(world.parking_status().parked_count <=
                                  limits.chunks - state.residents.size() &&
                              world.durable_chunk_count() <= limits.chunks,
                          "Checkpoint inventory limit");
        charge(state.residents.size() * sizeof(ChunkID));
        const auto live = world.snapshot_authoritative_chunks();
        RequireCheckpoint(live.size() <= limits.chunks, "Checkpoint chunk limit");
        for (const auto& chunk : live) {
            RequireCheckpoint(chunk != nullptr, "Missing checkpoint chunk");
            charge(sizeof(Chunk) + P::ChunkSnapshotInputByteCount(*chunk));
            if (!chunk->water_rest_level.empty() && std::binary_search(state.residents.begin(),
                                                                       state.residents.end(),
                                                                       chunk->get_id())) {
                const auto& rest = chunk->water_rest_level;
                RequireCheckpoint(
                    rest.size() <= 1024 && rest.size() == chunk->water_depth_mm.size() &&
                        std::ranges::all_of(rest, [](float f) { return std::isfinite(f); }),
                    "Invalid resident water rest level");
                charge(rest.size() * sizeof(float));
                state.rest_levels.emplace(chunk->get_id(), rest);
            }
            RequireCheckpoint(
                state.chunks.emplace(chunk->get_id(), FreezeCheckpointChunk(*chunk)).second,
                "Duplicate checkpoint chunk");
        }
        state.revision = Service::publication_revision();
        for (const auto& coords : world.durable_chunk_inventory()) {
            const auto found = state.chunks.find(Chunk::calculate_id(coords));
            if (found != state.chunks.end()) {
                RequireCheckpoint(found->second->has_simulation_authority(),
                                  "Unowned chunk shadows durable authority");
                continue;
            }
            RequireCheckpoint(state.chunks.size() + state.cold.size() < limits.chunks,
                              "Checkpoint cold chunk limit");
            charge(sizeof(IVec3));
            state.cold.push_back(coords);
        }
        report.chunks = state.chunks.size() + state.cold.size();
        state.directory = host.m_regionDurableDirectory;
        if (!state.cold.empty() && state.directory.empty())
            state.directory = host.GetWorldSaveDir();
        RequireCheckpoint(state.cold.empty() || !state.directory.empty(),
                          "Missing checkpoint cold source");
        state.indexed = host.m_regionRequiresIndex;
        for (const auto& [x, z] : world.authority_region_keys()) {
            const RegionKey key{x, z};
            state.regions.emplace(key, FrozenAuthority::Stamp(host.m_activeRegionLedger, key));
        }

        std::string owners;
        RequireCheckpoint(host.CaptureOwnerContinuation(owners),
                          "Checkpoint physics capture refused");
        charge(0);
        auto& members = state.members;
        RequireCheckpoint(host.PrepareWorldMetadataTo({}, true, members.metadata, &owners),
                          "Checkpoint metadata capture refused");
        charge(members.metadata.size());
        RequireCheckpoint(host.m_activeRegionLedger.records().size() <=
                              (limits.bytes - report.captured_bytes) /
                                  ActiveRegionLedger::kRecordBytes,
                          "Checkpoint ledger limit");
        members.ledger = host.m_activeRegionLedger.encode();
        charge(members.ledger.size());
        CheckpointWriter frames(std::min(limits.bytes, kMaxInputs));
        // A save refuses a world that holds one tool or cell serial in two places; so does a join.
        RequireCheckpoint(host.OwnedSerialsUnique(), "Checkpoint item serial held twice");
        CaptureCheckpointEntities(host, members, frames);
        charge(members.plants.size() + members.creatures.size() + members.containers.size());
        if (!members.containers.empty()) {
            RequireCheckpoint(host.m_containerTables != nullptr,
                              "Missing checkpoint container tables");
            Containers::ContainerSnapshot checked;
            std::string error;
            const auto& tables = *host.m_containerTables;
            if (!Containers::LoadContainerSnapshot(
                    members.containers, tables.definitions, tables.items, checked, error))
                throw std::runtime_error(error);
        }
        const auto notifications = host.CaptureGroundNotifications();
        std::size_t rejected = 0;
        members.ground = host.m_groundObjects.serialize(notifications, &rejected);
        RequireCheckpoint(!rejected && host.m_groundObjects.fits_file_budget(notifications),
                          "Checkpoint ground capture refused");
        charge(members.ground.size());
        members.fields = host.m_fieldPages.serialize();
        charge(members.fields.size());
        members.energy = CaptureEnergy(host);
        charge(members.energy.size());
        const auto pending =
            Pending::capture(host.m_simulationEventBus, host.m_energyFieldState.get());
        if (!pending.events.empty() || !pending.deposits.empty() ||
            (pending.next_sequence && !host.m_simulationEventBus.pending_count()))
            members.pending = pending.encode();
        charge(members.pending.size());

        state.runtime =
            host.CaptureRuntimeHashes(true, false, P::AuthoritySubHashMask::None, nullptr);
        members.traces = state.runtime.trace_fields;
        charge(members.traces.size() + state.runtime.trace_fields.size() +
               state.runtime.containers.size());
        members.explored = P::SerializeExploredAreas(host.m_exploredAreas);
        charge(members.explored.size());
        for (const auto& slot : kMembers) {
            const auto& member = members.*slot.value;
            RequireCheckpoint(member.size() <= slot.limit && (!slot.mandatory || !member.empty()),
                              "Invalid checkpoint member");
        }

        // Explicitly empty anchors disable the local fallback. Preserve the
        // distinction and any walking input staged for the next counted tick.
        CheckpointWriter inputs(std::min(limits.bytes, kMaxInputs));
        inputs.position(host.m_metadata.spawnPoint);
        inputs.number(host.m_replicatedSimulationAnchors.has_value(), 1);
        if (host.m_replicatedSimulationAnchors) {
            const auto& anchors = *host.m_replicatedSimulationAnchors;
            RequireCheckpoint(anchors.size() <= kMaxAnchors, "Checkpoint anchor limit");
            inputs.number(anchors.size(), 4);
            for (const auto& anchor : anchors)
                inputs.position(anchor);
        }
        inputs.number(host.m_pendingLocalSimulationAnchor.has_value(), 1);
        if (host.m_pendingLocalSimulationAnchor)
            inputs.position(*host.m_pendingLocalSimulationAnchor);
        RequireCheckpoint(host.m_traceMoverPrevious.size() <= kMaxObservers,
                          "Unsupported checkpoint trace observer");
        inputs.number(host.m_traceMoverPrevious.size(), 4);
        for (const auto& [id, previous] : host.m_traceMoverPrevious) {
            inputs.number(id);
            inputs.position(previous);
        }
        WriteTraceHistory(
            inputs, host.m_registry, host.m_traceFireStates, host.m_traceCaughtEntities);
        inputs.field(frames.finish());
        state.inputs = inputs.finish();
        charge(state.inputs.size());
        for (auto& slot : Modules(host, report.not_captured)) {
            RequireCheckpoint(state.modules.size() < kMaxModules, "Checkpoint module limit");
            std::string bytes;
            RequireCheckpoint(slot.codec.capture(slot.codec.state, bytes) &&
                                  bytes.size() <= slot.codec.max_bytes,
                              "Checkpoint module capture refused: " + slot.owner);
            charge(bytes.size());
            state.modules.emplace_back(std::move(slot), std::move(bytes));
        }
        if (const auto& components = host.RegisteredComponents(); !components.empty()) {
            std::string error;
            RequireCheckpoint(
                components.Encode(
                    host.m_registry, ComponentScope::All, state.components.emplace(), error),
                "Checkpoint component capture refused: " + error);
            charge(state.components->size());
        }
        state.captured_bytes = report.captured_bytes;
        return checkpoint;
    } catch (const std::exception& error) {
        report.error = error.what();
    } catch (...) {
        report.error = "Unknown checkpoint capture failure";
    }
    return nullptr;
}

bool RuntimeCheckpoint::Encode(std::string& output,
                               RuntimeCheckpointReport& report,
                               const std::stop_token& stop) const {
    report = {};
    const CheckpointTimer timer{report};
    try {
        const auto& state = *m_frozen;
        report.tick = state.tick;
        report.captured_bytes = state.captured_bytes;
        report.chunks = state.chunks.size() + state.cold.size();
        const auto check = [&] {
            RequireCheckpoint(!stop.stop_requested(), "Checkpoint encoding cancelled");
            RequireCheckpoint(state.cold.empty() ||
                                  state.revision == Service::publication_revision(),
                              "Checkpoint cold generation changed");
        };
        check();
        auto chunks = state.chunks;
        if (!state.cold.empty()) {
            const Service::ChunkReadBatch batch;
            for (const auto& coords : state.cold) {
                check();
                const auto read = Service::read_chunk(state.directory, coords, state.indexed);
                RequireCheckpoint(read.status == Service::ChunkReadStatus::Found && read.chunk &&
                                      read.chunk->has_simulation_authority(),
                                  "Checkpoint cold read failed");
                const auto bytes = sizeof(Chunk) + P::ChunkSnapshotInputByteCount(*read.chunk);
                RequireCheckpoint(bytes <= state.limits.bytes - report.captured_bytes,
                                  "Checkpoint cold byte limit");
                report.captured_bytes += bytes;
                RequireCheckpoint(chunks.emplace(read.chunk->get_id(), read.chunk).second,
                                  "Duplicate cold record");
            }
            check();
        }
        WorldStreamingState streamed;
        for (const auto id : state.residents)
            RequireCheckpoint(streamed.insert_chunk(chunks.at(id)),
                              "Checkpoint residency mismatch");
        std::map<RegionKey, P::PreparedRegionDigest> grouped;
        for (const auto& [id, chunk] : chunks) {
            (void)id;
            if (!chunk->has_simulation_authority())
                continue;
            RegionKey key;
            Service::region_coords_for_chunk(chunk->get_coords(), key.x, key.z);
            RequireCheckpoint(state.regions.contains(key), "Unregistered checkpoint region");
            grouped[key].chunks.push_back(chunk);
        }
        P::AuthorityRegionDigests projection;
        for (const auto& [key, frozen] : state.regions) {
            check();
            const auto digest = frozen ? *frozen : P::HashPreparedRegionDigest(grouped.at(key));
            projection.push_back({key, digest});
        }
        const auto hashes = P::CaptureAuthorityHashes(streamed,
                                                      state.cursor,
                                                      std::optional{std::move(projection)},
                                                      {},
                                                      state.runtime,
                                                      P::AuthorityCaptureParts::Composite);
        if (!hashes.capture.has_value())
            throw std::runtime_error("Checkpoint authority capture refused");
        const auto& hash = hashes.capture->composite;
        RequireCheckpoint(hash.size() == 16, "Invalid checkpoint authority capture");
        CheckpointWriter writer(state.limits.bytes);
        writer.append(kMagic);
        writer.number(kVersion, 4);
        writer.number(state.tick);
        writer.field(state.config);
        writer.field(hash);
        writer.field(state.inputs);
        for (const auto& slot : kMembers)
            writer.field(state.members.*slot.value);
        writer.number(chunks.size(), 4);
        for (const auto& [id, chunk] : chunks) {
            check();
            bool valid_water = false;
            const auto bytes = P::SerializeChunkRecordPayloadJson(*chunk, &valid_water);
            RequireCheckpoint(valid_water &&
                                  bytes.size() <= P::SavedInputLimits::kRegionRecordBytes,
                              "Checkpoint terrain or water encoding refused");
            writer.number(id);
            writer.number(chunk->has_simulation_authority(), 1);
            writer.field(bytes);
        }
        // The regional save codec regenerates these at initialization. Live
        // residents must retain the exact surface from before the boundary.
        writer.number(state.rest_levels.size(), 4);
        for (const auto& [id, rest] : state.rest_levels) {
            writer.number(id);
            writer.number(rest.size(), 4);
            for (const auto level : rest)
                writer.number(std::bit_cast<std::uint32_t>(level), 4);
        }
        writer.number(state.modules.size(), 4);
        for (const auto& [slot, value] : state.modules) {
            writer.field(slot.owner);
            writer.number(slot.codec.version, 4);
            writer.field(slot.schedule);
            writer.field(value);
        }
        if (state.components)
            writer.field(*state.components);
        auto bytes = writer.finish(true);
        check();
        report.authority_hash = hash;
        report.transfer_bytes = bytes.size();
        output.swap(bytes);
        return true;
    } catch (const std::exception& error) {
        report.error = error.what();
    } catch (...) {
        report.error = "Unknown checkpoint encoding failure";
    }
    return false;
}

namespace {
void StageCheckpoint(const fs::path& directory,
                     const CheckpointMembers& members,
                     Service::CheckpointReadScope& reads,
                     std::uint64_t tick,
                     const std::stop_token& stop) {
    ActiveRegionLedger ledger;
    std::string error;
    if (!ActiveRegionLedger::decode(members.ledger, ledger, error))
        throw std::runtime_error(error);
    RequireCheckpoint(ledger.header_tick() == tick, "Checkpoint ledger clock mismatch");
    std::vector<std::array<float, 3>> anchors;
    if (const auto& anchor = ledger.local_anchor())
        anchors.push_back({anchor->x, anchor->y, anchor->z});
    const Service::SaveOwnership ownership;
    Service::SaveFactsScope facts(directory);
    P::SaveTransaction transaction(directory, tick, std::move(anchors), &Service::member_digest);
    std::vector<std::string> errors;
    const auto checked = [&](bool ok) {
        if (!ok)
            throw std::runtime_error(errors.empty() ? "Checkpoint staging refused"
                                                    : errors.front());
        RequireCheckpoint(!stop.stop_requested(), "Checkpoint staging cancelled");
    };
    checked(facts.validate(&errors));
    checked(transaction.begin(&errors));
    checked(reads.save_chunks(directory, &errors));
    for (const auto& slot : kMembers) {
        const auto& member = members.*slot.value;
        if (!member.empty()) {
            checked(transaction.protect({slot.path}, &errors));
            checked(Service::write_member_bytes(directory, slot.path, member, &errors));
        }
    }
    checked(Service::finalize_indexed_envelope(directory, &errors));
    checked(transaction.commit(&errors));
    facts.run_deferred();
}

void ReadCheckpointChunks(CheckpointReader& input,
                          Service::CheckpointReadScope& reads,
                          RuntimeCheckpointReport& report,
                          const std::stop_token& stop) {
    report.chunks = input.count(Limits::kMaxChunks);
    std::optional<ChunkID> previous;
    for (std::size_t index = 0; index < report.chunks; ++index) {
        RequireCheckpoint(!stop.stop_requested(), "Checkpoint decoding cancelled");
        const auto id = input.number();
        RequireCheckpoint(!previous || id > *previous, "Unordered checkpoint chunks");
        previous = id;
        const bool owned = input.flag();
        const auto record = input.field(P::SavedInputLimits::kRegionRecordBytes);
        report.captured_bytes +=
            reads.add_chunk(id, owned, record, Limits::kMaxBytes - report.captured_bytes);
    }
}

using WaterLevels = std::vector<std::pair<ChunkID, std::vector<float>>>;

WaterLevels ReadWaterLevels(CheckpointReader& input, RuntimeCheckpointReport& report) {
    WaterLevels levels;
    const auto columns = input.count(report.chunks);
    std::optional<ChunkID> previous;
    for (std::size_t index = 0; index < columns; ++index) {
        const auto id = input.number();
        const auto cells = input.count(1024);
        RequireCheckpoint(cells > 0 && (!previous || id > *previous),
                          "Invalid checkpoint water column");
        previous = id;
        RequireCheckpoint(cells * sizeof(float) <= Limits::kMaxBytes - report.captured_bytes,
                          "Checkpoint water byte limit");
        report.captured_bytes += cells * sizeof(float);
        auto& column = levels.emplace_back(id, std::vector<float>(cells)).second;
        for (auto& level : column) {
            level = std::bit_cast<float>(static_cast<std::uint32_t>(input.number(4)));
            RequireCheckpoint(std::isfinite(level), "Nonfinite checkpoint water level");
        }
    }
    return levels;
}
} // namespace

RestoredCheckpointWorld::~RestoredCheckpointWorld() {
    m_session.reset();
    if (!m_directory.empty()) {
        std::error_code ignored;
        fs::remove_all(m_directory, ignored);
    }
}

std::unique_ptr<RestoredCheckpointWorld>
RuntimeCheckpoint::Restore(std::string_view bytes,
                           std::unique_ptr<GameSession> candidate,
                           const fs::path& scratch_parent,
                           RuntimeCheckpointReport& report,
                           const std::stop_token& stop) {
    report = {};
    const CheckpointTimer timer{report};
    try {
        RequireCheckpoint(candidate && candidate->m_transientWorld &&
                              candidate->m_continuationOptions.owner_continuation &&
                              candidate->GetSimulationTickCount() == 0 && Boundary(*candidate) &&
                              candidate->m_registry.storage<entt::entity>().free_list() == 0 &&
                              !candidate->RestoredOwnerContinuation(),
                          "Checkpoint requires a fresh isolated receiver");
        RequireCheckpoint(!stop.stop_requested() && bytes.size() >= 8 &&
                              bytes.size() <= Limits::kMaxBytes,
                          "Checkpoint transfer refused");
        report.transfer_bytes = bytes.size();
        const auto body = bytes.substr(0, bytes.size() - 8);
        CheckpointReader checksum(bytes.substr(body.size()));
        RequireCheckpoint(CheckpointDigest(body) == checksum.number(),
                          "Checkpoint checksum mismatch");
        CheckpointReader input(body);
        RequireCheckpoint(input.take(kMagic.size()) == kMagic && input.number(4) == kVersion,
                          "Unsupported runtime checkpoint version");
        report.tick = input.number();
        const auto config = input.field(64 * 1024);
        RequireCheckpoint(report.tick <= WorldClock::kTickLimit, "Invalid checkpoint tick");
        const auto refusal = ConfigurationRefusal(config, *candidate);
        RequireCheckpoint(refusal.empty(), refusal);
        const auto hash = input.field(16);
        RequireCheckpoint(hash.size() == 16, "Invalid checkpoint authority hash");
        CheckpointReader inputs(input.field(kMaxInputs));
        const auto spawn = inputs.position();
        std::optional<std::vector<Vec3>> anchors;
        if (inputs.flag()) {
            const auto count = inputs.count(kMaxAnchors);
            auto& values = anchors.emplace();
            values.reserve(kMaxAnchors);
            for (std::size_t i = 0; i < count; ++i)
                values.push_back(inputs.position());
        }
        std::optional<Vec3> local;
        if (inputs.flag())
            local = inputs.position();
        std::map<std::uint64_t, Vec3> observers;
        const auto observer_count = inputs.count(kMaxObservers);
        for (std::size_t i = 0; i < observer_count; ++i) {
            const auto id = inputs.number();
            RequireCheckpoint(observers.emplace(id, inputs.position()).second,
                              "Duplicate checkpoint trace observer");
        }
        const auto fire_count = inputs.count(kMaxObservers);
        const auto caught_count = inputs.count(kMaxObservers);
        CheckpointMembers members;
        for (const auto& slot : kMembers) {
            const auto value = input.field(slot.limit);
            RequireCheckpoint(!slot.mandatory || !value.empty(), "Missing checkpoint member");
            members.*slot.value = value;
            report.captured_bytes += value.size();
        }
        RequireCheckpoint(members.metadata.find('\0') == std::string::npos &&
                              P::AdmitMetadataText(members.metadata),
                          "Checkpoint metadata admission refused");
        const auto metadata = nlohmann::json::parse(members.metadata);
        const auto& point = metadata.at("spawnPoint");
        RequireCheckpoint(point.at("x") == spawn.x && point.at("y") == spawn.y &&
                              point.at("z") == spawn.z,
                          "Checkpoint spawn mismatch");
        const auto& owners = metadata.at("owner_continuation").get_ref<const std::string&>();
        RequireCheckpoint(metadata.at("presetIdentity") ==
                              P::StableChecksum(candidate->m_savedPresetJson),
                          "Checkpoint preset mismatch");
        std::optional<SessionPlayers> staged;
        auto result = std::unique_ptr<RestoredCheckpointWorld>(new RestoredCheckpointWorld);
        result->m_session = std::move(candidate);
        auto& receiver = *result->m_session;
        const auto prepared = [&] {
            const P::SavedJsonReadScope json_reads;
            P::SavedJsonReadScope::active()->remember(members.metadata, true, metadata);
            Service::CheckpointReadScope reads(members.plants, members.creatures);
            ReadCheckpointChunks(input, reads, report, stop);
            RequireCheckpoint(!scratch_parent.empty() && !stop.stop_requested(),
                              "Checkpoint staging refused");
            auto directory =
                fs::absolute(scratch_parent) / ("checkpoint-" + GameSession::GenerateWorldId());
            RequireCheckpoint(fs::create_directory(directory),
                              "Checkpoint scratch creation failed");
            result->m_directory = std::move(directory);
            StageCheckpoint(result->m_directory, members, reads, report.tick, stop);
            receiver.m_metadata.spawnPoint = spawn;
            std::string refused;
            // The host's players decide which bodies there are, not this world's own plan.
            if (receiver.BodyPlan() && !receiver.BindSavedBodies(owners, refused)) {
                throw std::runtime_error("Checkpoint bodies refused: " + refused);
            }
            return GameSession::PrepareWorldState(
                receiver.CaptureWorldPreparationOptions(), result->m_directory, stop);
        }();
        auto water = ReadWaterLevels(input, report);
        auto modules = Modules(receiver, report.not_captured);
        // These two codecs point into the caller's players, outside the isolated receiver.
        // Decode into a private copy and publish only after the authority check.
        auto* players = receiver.m_sessionPlayers;
        if (players) {
            staged.emplace(*players);
            receiver.m_sessionPlayers = &*staged;
        }
        RequireCheckpoint(input.count(kMaxModules) == modules.size(),
                          "Checkpoint module roster mismatch");
        std::vector<std::string> states;
        states.reserve(modules.size());
        for (auto& slot : modules) {
            auto& codec = slot.codec;
            RequireCheckpoint(input.field(Commands::Registry::MaxModuleName) == slot.owner,
                              "Checkpoint module roster mismatch");
            RequireCheckpoint(input.number(4) == codec.version && input.field(64) == slot.schedule,
                              "Incompatible checkpoint module: " + slot.owner);
            states.emplace_back(input.field(codec.max_bytes));
            report.captured_bytes += states.back().size();
            if (players && staged &&
                (codec.state == &players->m_roster || codec.state == &players->m_actions)) {
                codec.state = codec.state == &players->m_roster
                                  ? static_cast<void*>(&staged->m_roster)
                                  : static_cast<void*>(&staged->m_actions);
                RequireCheckpoint(codec.restore(codec.state, states.back()),
                                  "Checkpoint module restore refused: " + slot.owner);
                codec.restore = nullptr;
            }
        }
        const auto& components = receiver.RegisteredComponents();
        std::string records;
        std::vector<ComponentBlock> blocks;
        if (!components.empty()) {
            records = input.field(ComponentRegistry::kMaxBytes);
            report.captured_bytes += records.size();
            std::string error;
            if (!DecodeComponentBlocks(records, blocks, error) ||
                !components.Admit(blocks, error)) {
                throw std::runtime_error("Checkpoint components refused: " + error);
            }
        }
        input.end();
        if (!receiver.AdoptCheckpoint(prepared, std::move(blocks), report.tick)) {
            throw std::runtime_error("Checkpoint adoption refused: " +
                                     receiver.GetWorldOpenError());
        }
        const auto* restored = receiver.RestoredOwnerContinuation();
        RequireCheckpoint(restored && restored->simulation_tick == report.tick &&
                              receiver.GetSimulationTickCount() == report.tick &&
                              Boundary(receiver) && Configuration(receiver) == config,
                          "Checkpoint tick or owner mismatch");
        for (auto& [id, levels] : water) {
            const auto chunk = receiver.GetWorldSystem()->find_streamed_chunk(Chunk::decode_id(id));
            RequireCheckpoint(chunk && chunk->get_id() == id &&
                                  chunk->water_depth_mm.size() == levels.size(),
                              "Invalid checkpoint water column");
            chunk->water_rest_level = std::move(levels);
        }
        // The state of a module can name records, such as the props of a running tumble.
        for (std::size_t i = 0; i < modules.size(); ++i) {
            const auto& codec = modules[i].codec;
            std::string checked;
            RequireCheckpoint((!codec.restore || codec.restore(codec.state, states[i])) &&
                                  codec.capture(codec.state, checked) && checked == states[i],
                              "Checkpoint module restore refused: " + modules[i].owner);
        }
        if (!components.empty()) {
            std::string checked;
            std::string error;
            RequireCheckpoint(
                components.Encode(receiver.m_registry, ComponentScope::All, checked, error) &&
                    checked == records,
                "Checkpoint component restore refused: " + error);
        }
        receiver.m_replicatedSimulationAnchors = std::move(anchors);
        receiver.m_pendingLocalSimulationAnchor = local;
        receiver.m_traceMoverPrevious = std::move(observers);
        if (fire_count || caught_count) {
            const CheckpointTraceOwners entities(receiver.m_registry);
            for (std::size_t i = 0; i < fire_count; ++i) {
                const auto entity = entities.fires.at(inputs.number());
                const auto state = static_cast<std::uint8_t>(inputs.number(1));
                RequireCheckpoint(state < static_cast<std::uint8_t>(Components::BurnState::Count) &&
                                      receiver.m_traceFireStates.emplace(entity, state).second,
                                  "Invalid checkpoint fire observation");
            }
            for (std::size_t i = 0; i < caught_count; ++i)
                RequireCheckpoint(
                    receiver.m_traceCaughtEntities.insert(entities.caught.at(inputs.number()))
                        .second,
                    "Duplicate checkpoint creature observation");
        }
        CheckpointReader frames(inputs.field(kMaxInputs));
        RestoreContainerFrames(frames, receiver.m_registry);
        frames.end();
        inputs.end();
        for (const auto& avatar : restored->avatars)
            result->m_avatars.push_back(avatar.avatar);
        receiver.ConfigureOwnerContinuation(result->m_avatars,
                                            static_cast<std::uint32_t>(result->m_avatars.size()),
                                            restored->moving_anchor,
                                            restored->water_smoke);
        if (staged) {
            std::string reason;
            if (!staged->BindRestored(receiver, reason)) {
                throw std::runtime_error("Checkpoint players refused: " + reason);
            }
        }
        std::string exact;
        RequireCheckpoint(receiver.CaptureOwnerContinuation(exact) && exact == owners,
                          "Checkpoint physics verification failed");
        const auto verified =
            receiver.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        receiver.m_sessionPlayers = players;
        RequireCheckpoint(verified.capture.has_value() && verified.capture->composite == hash &&
                              !stop.stop_requested(),
                          "Checkpoint authority verification failed");
        report.authority_hash = hash;
        receiver.m_restoredFrom = result->m_directory;
        if (players && staged) {
            *players = std::move(*staged);
        }
        return result;
    } catch (const std::exception& error) {
        report.error = error.what();
    } catch (...) {
        report.error = "Unknown checkpoint restore failure";
    }
    return nullptr;
}

RuntimeCheckpointSource::RuntimeCheckpointSource(GameSession& host, RuntimeCheckpointLimits limits)
    : m_host(host)
    , m_limits(limits) {}

RuntimeCheckpointSource::~RuntimeCheckpointSource() = default;

Net::JoinWork RuntimeCheckpointSource::Retry() {
    if (++m_failures < kTries)
        return Net::JoinWork::Pending;
    m_failures = 0;
    m_published = m_report;
    return Net::JoinWork::Failed;
}

Net::JoinWork RuntimeCheckpointSource::Poll(Net::JoinCheckpoint& output) {
    if (m_frozen) {
        if (!m_done.load(std::memory_order_acquire))
            return Net::JoinWork::Pending;
        m_worker.join();
        m_frozen.reset();
        if (!m_encoded)
            return Retry();
        m_failures = 0;
        m_published = m_report;
        output = {m_report.tick, std::make_shared<const std::string>(std::move(m_bytes))};
        m_bytes = {};
        return Net::JoinWork::Ready;
    }
    m_report = {};
    m_frozen = RuntimeCheckpoint::Capture(m_host, m_report, m_limits);
    if (!m_frozen)
        return Retry();
    m_done.store(false, std::memory_order_relaxed);
    m_worker = std::jthread([this](const std::stop_token& stop) {
        m_encoded = m_frozen->Encode(m_bytes, m_report, stop);
        m_done.store(true, std::memory_order_release);
    });
    return Net::JoinWork::Pending;
}

} // namespace Luminumbra::world
