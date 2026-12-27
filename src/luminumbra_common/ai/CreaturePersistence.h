#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <entt/entt.hpp>
#include <nlohmann/json.hpp>

#include "DistantContentLimits.h"
#include "DistantPolicy.h"
#include "LifeStage.h"
#include "world/ActiveRegionLedger.h"
#include "world/GroundObjectStore.h"

namespace Luminumbra::Ecs {
struct EntityRegistrySnapshot;
}

namespace luminumbra::ai {

// Preserve the legacy payload budget; only controller stamping earns extra bytes.
inline constexpr std::size_t kMaxCreatureBytes = 64u * 1024u * 1024u;
// The largest compact stamp uses false (one byte longer than true), plus its comma.
inline constexpr std::size_t kCreatureControllerStampBytes =
    sizeof(R"(,"Controller":{"data":{"physics_controlled":false},"version":1})") - 1;
// Callers must first bound count by kMaxCreatures. Only present compact metadata earns credit.
inline constexpr std::size_t CreatureByteLimit(std::size_t count, std::size_t controller_bytes) {
    const auto allowance = count * kCreatureControllerStampBytes;
    return kMaxCreatureBytes + (controller_bytes < allowance ? controller_bytes : allowance);
}
inline constexpr std::size_t kMaxStampedCreatureBytes =
    CreatureByteLimit(kMaxCreatures, (kMaxCreatures * kCreatureControllerStampBytes));
// Objects use the vector collection budget, which covers the complete component inventory.
inline constexpr std::size_t kMaxCreatureObjectKeys = kMaxCreatureVector;
inline constexpr std::size_t kMaxCreatureNodes = 4u * 1024u * 1024u;
// Controller member key, two objects, three field keys, version and participation values.
inline constexpr std::size_t kCreatureControllerStampNodes = 8;
inline constexpr std::size_t CreatureNodeLimit(std::size_t count, std::size_t controller_nodes) {
    const auto allowance = count * kCreatureControllerStampNodes;
    return kMaxCreatureNodes + (controller_nodes < allowance ? controller_nodes : allowance);
}
// A u32 rate shifted by 32 or more is zero: ring 31 is the last useful ring.
inline constexpr int kMaxCreatureEmitterRadius = 31;
inline constexpr const char* kCreaturePath = "chunks/region/creature-entities.json";
inline constexpr const char* kCreatureSchema = "luminumbra.creature_entities.v1";
// Written only when a creature carries a body continuation. Every other world keeps v1.
inline constexpr const char* kCreatureBodySchema = "luminumbra.creature_entities.v2";

struct CreatureRecord {
    std::uint64_t id = 0;
    // Sorted names; each value is {version: 1, data: {...}}. Presence is authoritative.
    nlohmann::json components = nlohmann::json::object();
};
struct CreatureSnapshot {
    std::vector<CreatureRecord> entities;
};
struct CreatureSnapshotOptions {
    // Admit body continuations. Off, a body or a v2 document is refused, never dropped.
    bool bodies = false;
};

// Throws on unadmitted entities, unsupported references or invalid component payloads.
CreatureSnapshot BuildCreatureSnapshot(const entt::registry& registry);
CreatureSnapshot BuildCreatureSnapshot(const entt::registry& registry,
                                       const CreatureSnapshotOptions& options);
std::string SerializeCreatureSnapshot(const CreatureSnapshot& snapshot);
// Stable checkpoint bytes include session-only participants without admitting
// them to the durable creature format. Empty ecology contributes no bytes.
std::string BuildEcologyProjection(const entt::registry& registry);

// Where a saved animal stands for the wildlife limits, read from its record without building it.
// Fields are read with the archive's own reader, so a record the loader accepts is read the same
// way here. A record that lacks a field or holds a bad one throws `std::exception`.
struct CreatureRecordPlace {
    SquareKey square;
    bool living = false; // neither dead nor eaten
    bool predator = false;
};
[[nodiscard]] CreatureRecordPlace CreatureRecordPlaceOf(const CreatureRecord& record);
// Strict, bounded, transactional decode; out changes only on success.
bool LoadCreatureSnapshot(std::string_view bytes, CreatureSnapshot& out, std::string& error);
bool LoadCreatureSnapshot(std::string_view bytes,
                          CreatureSnapshot& out,
                          std::string& error,
                          const CreatureSnapshotOptions& options);
bool ValidateCreatureSnapshot(const CreatureSnapshot& snapshot,
                              const Luminumbra::world::ActiveRegionLedger& ledger,
                              const Luminumbra::world::GroundObjectStore& ground,
                              const Luminumbra::Ecs::EntityRegistrySnapshot& plants,
                              std::string& error);
// Decodes and resolves all refusal-producing input in scratch state before destination mutation.
// Durable plant targets must already be present in registry. No runtime avatars are created.
void ApplyCreatureSnapshot(entt::registry& registry, const CreatureSnapshot& snapshot);
std::string CreatureRegionProjection(const entt::registry& registry,
                                     Luminumbra::world::RegionKey key);

struct FounderCreature {
    std::uint64_t persistent_id;
    Luminumbra::world::RegionKey region;
    std::uint64_t tick;
    Luminumbra::Vec3 position;
    std::uint16_t species;
    bool predator;
    bool nocturnal;
    bool female;
    // Set for worlds with natural lifetimes. Others found animals that never die of old age.
    std::optional<StartingLife> life = std::nullopt;
};
// Gives an empty entity the durable components of a region-owned animal. The caller
// owns the persistent id and destroys the entity if the admission is refused.
void InstallFounderCreature(entt::registry& registry,
                            entt::entity entity,
                            const FounderCreature& founder);

} // namespace luminumbra::ai
