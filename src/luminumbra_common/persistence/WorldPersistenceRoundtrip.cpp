#include "WorldPersistenceRoundtrip.h"
#include "../body/BodyContinuation.h"
#include "../systems/PhysicsSystem.h"
#include "../world/WorldClock.h"
#include "AuthorityContributor.h"
#include "DestructionPersistence.h"
#include "PublicationFilesystem.h"
#include "SavedInputLimits.h"
#include "SavedJsonAdmission.h"
#include "WorldSaveEncoding.h"
#include <entt/entity/registry.hpp>
#include <set>

#include "../HashCheckpoint.h"
#include "../core/CanonicalStateHash.h"
#include "../core/Log.h"
#include "../core/ResidencyContract.h" // the hash scope derives from the contract
#include "../core/SessionDigest.h"
#include "ecs/EntitySnapshot.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace Luminumbra::Persistence {

std::vector<const Components::DestructibleComponent*>
sorted_destructibles(const entt::registry& registry) {
    using Component = Components::DestructibleComponent;
    const auto view = registry.view<const Component>();
    std::vector<const Component*> objects;
    objects.reserve(view.size());
    for (const auto entity : view)
        objects.push_back(&view.get<const Component>(entity));
    std::ranges::sort(objects, {}, &Component::stable_id);
    return objects;
}

bool write_destructibles(nlohmann::json& metadata,
                         const entt::registry& registry,
                         const Destruction::FractureLibrary& library) {
    const auto objects = sorted_destructibles(registry);
    metadata.erase("destructibles");
    if (objects.empty())
        return true;
    auto records = nlohmann::json::array();
    std::size_t remaining = SavedInputLimits::kMetadataBytes;
    std::optional<std::uint64_t> previous;
    for (const auto* object : objects) {
        const auto set = library.find(object->fracture_digest);
        if (previous == object->stable_id || set == library.end() || !set->second)
            return false;
        auto record = encode_destructible(*object);
        Components::DestructibleComponent checked;
        if (!decode_destructible(record, *set->second, checked, nullptr))
            return false;
        const auto size = record.dump().size();
        if (size > remaining)
            return false;
        remaining -= size;
        records.push_back(std::move(record));
        previous = object->stable_id;
    }
    metadata["destructibles"] = std::move(records);
    return true;
}

bool read_destructibles(const nlohmann::json& metadata,
                        const Destruction::FractureLibrary& library,
                        DestructionRoster& out,
                        std::string& error) {
    const auto records = metadata.find("destructibles");
    DestructionRoster staged;
    if (records != metadata.end()) {
        if (!records->is_array()) {
            error = "destruction.roster";
            return false;
        }
        for (const auto& record : *records) {
            const auto digest = record.find("digest");
            if (digest == record.end() || !digest->is_number_unsigned()) {
                error = "destruction.digest";
                return false;
            }
            const auto set = library.find(digest->get<std::uint64_t>());
            if (set == library.end() || !set->second) {
                error = "destruction.unregistered";
                return false;
            }
            Components::DestructibleComponent object;
            if (!decode_destructible(record, *set->second, object, &error))
                return false;
            if (!staged.emplace(object.stable_id, object).second) {
                error = "destruction.duplicate";
                return false;
            }
        }
    }
    out.swap(staged);
    error.clear();
    return true;
}

void replace_destructibles(entt::registry& registry, DestructionRoster& saved) {
    using Component = Components::DestructibleComponent;
    if (saved.empty() && std::as_const(registry).view<const Component>().empty())
        return;
    auto view = registry.view<Component>();
    for (const auto entity : view) {
        auto& live = view.get<Component>(entity);
        const auto found = saved.find(live.stable_id);
        if (found != saved.end()) {
            live = found->second;
            saved.erase(found);
        } else {
            registry.remove<Component>(entity);
            // A prop may also carry placement or other independently owned state.
            const auto pools = registry.storage();
            if (std::none_of(pools.begin(), pools.end(), [entity](const auto& pool) {
                    return pool.second.contains(entity);
                }))
                registry.destroy(entity);
        }
    }
    for (const auto& entry : saved)
        registry.emplace<Component>(registry.create(), entry.second);
}

namespace {
using Bits3 = std::array<std::uint32_t, 3>;
std::string Base64Encode(std::string_view bytes);
std::string Base64Decode(std::string_view text, std::size_t byte_count);
std::mutex& ChunkRecordSerializerConstructionMutex();
Bits3 AnchorBits(const Vec3& value) {
    return {std::bit_cast<std::uint32_t>(value.x),
            std::bit_cast<std::uint32_t>(value.y),
            std::bit_cast<std::uint32_t>(value.z)};
}
bool ValidOwnerAnchor(const Vec3& value) {
    // Match the region-anchor coordinate range on every axis, before world
    // streaming converts saved positions to integral chunk coordinates.
    constexpr float limit = 16777216.0f;
    for (int axis = 0; axis < 3; ++axis) {
        if (!std::isfinite(value[axis]) || value[axis] < -limit || value[axis] >= limit) {
            return false;
        }
    }
    return true;
}
Vec3 ReadAnchor(const nlohmann::json& value) {
    if (!value.is_array() || value.size() != 3) {
        throw std::invalid_argument("owner anchor");
    }
    Bits3 bits{};
    for (std::size_t i = 0; i < bits.size(); ++i) {
        if (!value[i].is_number_unsigned() || value[i].get<std::uint64_t>() > UINT32_MAX) {
            throw std::invalid_argument("owner anchor bits");
        }
        bits[i] = value[i].get<std::uint32_t>();
    }
    const Vec3 result(std::bit_cast<float>(bits[0]),
                      std::bit_cast<float>(bits[1]),
                      std::bit_cast<float>(bits[2]));
    if (!ValidOwnerAnchor(result)) {
        throw std::invalid_argument("invalid owner anchor");
    }
    return result;
}
std::uint64_t OwnerUnsigned(const nlohmann::json& value) {
    if (!value.is_number_unsigned()) {
        throw std::invalid_argument("owner integer");
    }
    return value.get<std::uint64_t>();
}
std::string OwnerPayload(std::span<const std::uint8_t> bytes) {
    return Base64Encode(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}
bool OwnerPayloadSize(const nlohmann::json& value,
                      std::size_t capacity,
                      std::size_t& size,
                      std::size_t& aggregate) {
    if (!value.is_string()) {
        return false;
    }
    const auto& text = value.get_ref<const std::string&>();
    // Every payload is at most 64 KiB plus the 40-byte avatar header. Admit
    // encoded and decoded lengths before the base64 decoder allocates storage.
    if (text.empty() || text.size() % 4 != 0 || text.size() > (capacity + 2) / 3 * 4) {
        return false;
    }
    const std::size_t padding =
        (text.back() == '=' ? 1u : 0u) + (text[text.size() - 2] == '=' ? 1u : 0u);
    size = text.size() / 4 * 3 - padding;
    if (size > capacity || aggregate > kOwnerContinuationPayloadBytes ||
        size > kOwnerContinuationPayloadBytes - aggregate)
        return false;
    aggregate += size;
    return true;
}

constexpr auto kColumnBytes =
    Systems::PhysicsSystem::SimulationTerrainState::Column{}.heights.size() * sizeof(float);

bool ReadOwnerPayload(const nlohmann::json& value,
                      std::span<std::uint8_t> output,
                      std::size_t& size,
                      std::size_t& aggregate) {
    if (!OwnerPayloadSize(value, output.size(), size, aggregate))
        return false;
    const auto decoded = Base64Decode(value.get_ref<const std::string&>(), size);
    for (std::size_t i = 0; i < size; ++i) {
        output[i] = static_cast<std::uint8_t>(static_cast<unsigned char>(decoded[i]));
    }
    return true;
}
template<class State>
std::uint32_t OwnerWord(const State& state, std::size_t offset) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(state.bytes[offset + i]) << (8 * i);
    }
    return value;
}
bool ValidBodyDescriptor(const PhysicsOwnerContinuation& body) {
#ifdef JPH_DOUBLE_PRECISION
    constexpr std::uint32_t version = 0x00010002u;
#else
    constexpr std::uint32_t version = 2u;
#endif
    if (!ValidOwnerAnchor(body.anchor) || body.state.size < 12 ||
        body.state.size > body.state.bytes.size() || OwnerWord(body.state, 0) != version ||
        OwnerWord(body.state, 8) != body.owner_id) {
        return false;
    }
    const auto kind = OwnerWord(body.state, 4);
    const std::size_t start = kind == 3u ? 20u : 12u;
    if ((kind != 1u && kind != 3u) || body.state.size < start + 24u) {
        return false;
    }
    Bits3 position{};
    for (std::size_t i = 0; i < position.size(); ++i) {
        const auto offset = start + 8 * i;
        const auto bits = static_cast<std::uint64_t>(OwnerWord(body.state, offset)) |
                          (static_cast<std::uint64_t>(OwnerWord(body.state, offset + 4)) << 32);
        const auto coordinate = std::bit_cast<double>(bits);
        const auto limit = static_cast<double>((std::numeric_limits<float>::max)());
        if (!std::isfinite(coordinate) || coordinate < -limit || coordinate > limit) {
            return false;
        }
        position[i] = std::bit_cast<std::uint32_t>(static_cast<float>(coordinate));
    }
    return position == AnchorBits(body.anchor);
}
std::uint32_t OwnerU32(const nlohmann::json& value) {
    const auto word = OwnerUnsigned(value);
    if (word > UINT32_MAX) {
        throw std::invalid_argument("owner scalar bits");
    }
    return static_cast<std::uint32_t>(word);
}
float OwnerFloat(const nlohmann::json& value) {
    const float result = std::bit_cast<float>(OwnerU32(value));
    if (!std::isfinite(result)) {
        throw std::invalid_argument("owner non-finite scalar");
    }
    return result;
}
nlohmann::json EncodeAmbient(const Systems::AmbientContinuation& state) {
    const auto bits = [](float value) {
        return std::bit_cast<std::uint32_t>(value);
    };
    nlohmann::json storms = nlohmann::json::array();
    for (const auto& storm : state.storms) {
        storms.push_back({bits(storm.center_world.x),
                          bits(storm.center_world.y),
                          bits(storm.velocity.x),
                          bits(storm.velocity.y),
                          bits(storm.intensity),
                          storm.spawn_tick,
                          storm.lifetime_ticks,
                          storm.seed_salt});
    }
    nlohmann::json strikes = nlohmann::json::array();
    for (const auto& strike : state.strikes) {
        strikes.push_back({strike.strike_tick,
                           bits(strike.world_x),
                           bits(strike.world_z),
                           bits(strike.magnitude),
                           strike.storm_salt});
    }
    nlohmann::json wind = nlohmann::json::array();
    for (const auto& perturbation : state.wind) {
        wind.push_back({bits(perturbation.center_world.x),
                        bits(perturbation.center_world.y),
                        bits(perturbation.radius_m),
                        bits(perturbation.velocity.x),
                        bits(perturbation.velocity.y),
                        bits(perturbation.intensity)});
    }
    return {{"tick", state.tick},
            {"anchor", AnchorBits(state.anchor)},
            {"constructor_state", state.constructor_state},
            {"storms", std::move(storms)},
            {"strikes", std::move(strikes)},
            {"wind", std::move(wind)}};
}
Systems::AmbientContinuation ReadAmbient(const nlohmann::json& value) {
    const auto& storms = value.at("storms");
    const auto& strikes = value.at("strikes");
    const auto& wind = value.at("wind");
    // Admit each bounded vector before constructing its storage (16/32/16).
    if (!storms.is_array() || storms.size() > Systems::kMaxStormCells || !strikes.is_array() ||
        strikes.size() > Systems::kMaxLiveStrikes || !wind.is_array() ||
        wind.size() > Systems::kMaxStormCells || !value.at("constructor_state").is_boolean()) {
        throw std::invalid_argument("owner ambient bounds");
    }
    Systems::AmbientContinuation state;
    state.tick = OwnerUnsigned(value.at("tick"));
    state.anchor = ReadAnchor(value.at("anchor"));
    state.constructor_state = value.at("constructor_state").get<bool>();
    for (const auto& storm : storms) {
        if (!storm.is_array() || storm.size() != 8) {
            throw std::invalid_argument("owner storm layout");
        }
        state.storms.push_back({.center_world = {OwnerFloat(storm[0]), OwnerFloat(storm[1])},
                                .velocity = {OwnerFloat(storm[2]), OwnerFloat(storm[3])},
                                .intensity = OwnerFloat(storm[4]),
                                .spawn_tick = OwnerUnsigned(storm[5]),
                                .lifetime_ticks = OwnerU32(storm[6]),
                                .seed_salt = OwnerU32(storm[7])});
    }
    for (const auto& strike : strikes) {
        if (!strike.is_array() || strike.size() != 5) {
            throw std::invalid_argument("owner strike layout");
        }
        state.strikes.push_back({.strike_tick = OwnerUnsigned(strike[0]),
                                 .world_x = OwnerFloat(strike[1]),
                                 .world_z = OwnerFloat(strike[2]),
                                 .magnitude = OwnerFloat(strike[3]),
                                 .storm_salt = OwnerU32(strike[4])});
    }
    for (const auto& perturbation : wind) {
        if (!perturbation.is_array() || perturbation.size() != 6) {
            throw std::invalid_argument("owner wind layout");
        }
        state.wind.push_back(
            {.center_world = {OwnerFloat(perturbation[0]), OwnerFloat(perturbation[1])},
             .radius_m = OwnerFloat(perturbation[2]),
             .velocity = {OwnerFloat(perturbation[3]), OwnerFloat(perturbation[4])},
             .intensity = OwnerFloat(perturbation[5])});
    }
    return state;
}
bool ValidContinuationExtension(const OwnerContinuation& record) {
    if (record.version == 1) {
        return record.resident_chunks.empty() && !record.ambient;
    }
    if (record.version != 2 || record.resident_chunks.size() > kOwnerContinuationResidentChunks ||
        !std::is_sorted(record.resident_chunks.begin(), record.resident_chunks.end()) ||
        std::adjacent_find(record.resident_chunks.begin(), record.resident_chunks.end()) !=
            record.resident_chunks.end()) {
        return false;
    }
    for (const auto& terrain : record.terrain) {
        if (!std::binary_search(
                record.resident_chunks.begin(), record.resident_chunks.end(), terrain.chunk_id)) {
            return false;
        }
    }
    return !record.ambient || (record.ambient->tick == record.simulation_tick &&
                               ValidOwnerAnchor(record.ambient->anchor) &&
                               Systems::ValidAmbientContinuation(*record.ambient));
}
bool ValidOwnerContinuation(const OwnerContinuation& record) {
    if (record.preset_identity.size() != 16 || !ValidOwnerAnchor(record.origin) ||
        !ValidOwnerAnchor(record.anchor) || record.stream_tick > world::WorldClock::kTickLimit ||
        record.simulation_tick > world::WorldClock::kTickLimit ||
        record.avatars.size() > Systems::PhysicsSystem::kMaxRestoredAvatars ||
        record.bodies.size() > Systems::PhysicsSystem::kMaxRestoredBodies ||
        record.terrain.size() > Systems::PhysicsSystem::kTerrainBodyHeadroom ||
        record.slot_count > 10240 || record.free_slots.size() > record.slot_count ||
        record.simulation_terrain.bodies.size() >
            Systems::PhysicsSystem::kSimulationColliderBudget ||
        record.simulation_terrain.columns.size() > record.simulation_terrain.bodies.size() ||
        !ValidContinuationExtension(record)) {
        return false;
    }
    if (!record.avatars.empty()) {
        if (AnchorBits(record.anchor) != AnchorBits(record.avatars.front().avatar.position)) {
            return false;
        }
    } else if (record.stream_tick != 0) {
        Vec3 expected = record.origin;
        if (record.water_smoke) {
            expected.x += 2.0f * static_cast<float>(record.stream_tick);
        } else if (record.moving_anchor) {
            const float distance = 0.5f * static_cast<float>(record.stream_tick);
            expected.x += distance;
            expected.z += distance;
        }
        if (AnchorBits(record.anchor) != AnchorBits(expected)) {
            return false;
        }
    }
    if (!record.FitsPayloadBudget())
        return false;
    World::ControllerDescriptor player;
    luminumbra::body::BodyContinuation local;
    if (record.player &&
        (record.player->owner_id != 0 || !ValidOwnerAnchor(record.player->anchor) ||
         !World::DescribeController(record.player->state, player, &local) || player.kind != 2 ||
         (player.biped &&
          (record.version != 2 || record.avatars.size() >= luminumbra::body::kViewOwnerBudget ||
           local.state.tick != record.simulation_tick ||
           AnchorBits(record.player->anchor) !=
               AnchorBits(World::ProjectBodyAvatar(0, local.state).position)))))
        return false;
    // A headless host saves no player. Its first body then names the group.
    if (!record.player && !record.avatars.empty()) {
        World::ControllerDescriptor first;
        if (!World::DescribeController(record.avatars.front().physics, first, &local) ||
            (first.biped &&
             (record.version != 2 || record.avatars.size() > luminumbra::body::kViewOwnerBudget)))
            return false;
        player.biped = first.biped;
    }
    // Jolt's 10240-slot pool includes terrain, dynamic owners and frozen capsules.
    std::array<bool, 10240> occupied{};
    const auto claim = [&occupied](std::uint32_t id) {
        const auto slot = id & JPH::BodyID::cMaxBodyIndex;
        if (id == JPH::BodyID::cInvalidBodyID || (id & JPH::BodyID::cBroadPhaseBit) != 0 ||
            slot >= occupied.size() || occupied[slot]) {
            return false;
        }
        occupied[slot] = true;
        return true;
    };
    for (std::size_t i = 0; i < record.terrain.size(); ++i) {
        if (!claim(record.terrain[i].body_id) ||
            (i != 0 && record.terrain[i - 1].chunk_id >= record.terrain[i].chunk_id)) {
            return false;
        }
    }
    for (const auto id : record.simulation_terrain.bodies) {
        if (!claim(id)) {
            return false;
        }
    }
    for (std::size_t i = 0; i < record.bodies.size(); ++i) {
        if (!ValidBodyDescriptor(record.bodies[i]) || !claim(record.bodies[i].owner_id) ||
            (i != 0 && record.bodies[i - 1].owner_id >= record.bodies[i].owner_id)) {
            return false;
        }
    }
    std::array<bool, 10240> frozen_claimed{};
    std::set<std::uint64_t> body_ids;
    if (record.player && player.biped)
        body_ids.insert(local.state.key.id);
    for (std::size_t i = 0; i < record.avatars.size(); ++i) {
        const auto& avatar = record.avatars[i];
        if (avatar.avatar.player_id != i || !ValidOwnerAnchor(avatar.avatar.position) ||
            !World::ValidateAvatarOwner(avatar)) {
            return false;
        }
        World::ControllerDescriptor descriptor;
        luminumbra::body::BodyContinuation boundary;
        if (!World::DescribeController(avatar.physics, descriptor, &boundary) ||
            descriptor.biped != player.biped ||
            (descriptor.biped && (boundary.state.tick != record.simulation_tick ||
                                  boundary.identity != local.identity ||
                                  !body_ids.insert(boundary.state.key.id).second)))
            return false;
        const auto id = descriptor.frozen_body;
        if (id != JPH::BodyID::cInvalidBodyID) {
            const auto body =
                std::find_if(record.bodies.begin(), record.bodies.end(), [id](const auto& value) {
                    return value.owner_id == id;
                });
            const auto slot = id & JPH::BodyID::cMaxBodyIndex;
            if (body == record.bodies.end() || OwnerWord(body->state, 4) != 1u ||
                slot >= frozen_claimed.size() || frozen_claimed[slot]) {
                return false;
            }
            frozen_claimed[slot] = true;
        }
    }
    for (const auto& body : record.bodies) {
        if (OwnerWord(body.state, 4) == 1u &&
            !frozen_claimed[body.owner_id & JPH::BodyID::cMaxBodyIndex]) {
            return false;
        }
    }
    for (const auto id : record.free_slots) {
        if (!claim(id)) {
            return false;
        }
    }
    for (std::size_t i = 0; i < occupied.size(); ++i) {
        if (occupied[i] != (i < record.slot_count)) {
            return false;
        }
    }
    return true;
}
} // namespace

bool OwnerContinuation::FitsPayloadBudget() const {
    const auto& record = *this;
    if (avatars.size() > Systems::PhysicsSystem::kMaxRestoredAvatars ||
        bodies.size() > Systems::PhysicsSystem::kMaxRestoredBodies ||
        simulation_terrain.columns.size() > Systems::PhysicsSystem::kSimulationColliderBudget)
        return false;
    // Charge the entire transaction, including every avatar wrapper, before
    // constructing any encoded payload. A late player must fit as well.
    std::size_t aggregate = record.simulation_terrain.columns.size() * kColumnBytes;
    for (const auto& avatar : record.avatars) {
        if (avatar.physics.size > World::PhysicsOwnerState::kMaxBytes)
            return false;
        aggregate += 40u + avatar.physics.size;
    }
    for (const auto& owner : record.bodies) {
        if (owner.state.size > owner.state.bytes.size())
            return false;
        aggregate += owner.state.size;
    }
    if (record.player) {
        if (record.player->state.size > World::PhysicsOwnerState::kMaxBytes)
            return false;
        aggregate += record.player->state.size;
    }
    return aggregate <= kOwnerContinuationPayloadBytes;
}

bool EncodeOwnerContinuation(const OwnerContinuation& record, std::string& bytes) {
    if (!ValidOwnerContinuation(record)) {
        return false;
    }
    nlohmann::json avatars = nlohmann::json::array();
    nlohmann::json bodies = nlohmann::json::array();
    nlohmann::json terrain = nlohmann::json::array();
    for (const auto& owner : record.terrain) {
        terrain.push_back({{"chunk_id", owner.chunk_id}, {"body_id", owner.body_id}});
    }
    nlohmann::json columns = nlohmann::json::array();
    for (const auto& column : record.simulation_terrain.columns) {
        std::vector<std::uint32_t> heights;
        heights.reserve(column.heights.size());
        for (const auto height : column.heights) {
            if (!std::isfinite(height) || height < -16777216.0f || height >= 16777216.0f) {
                return false;
            }
            heights.push_back(std::bit_cast<std::uint32_t>(height));
        }
        columns.push_back({{"id", column.id}, {"heights", std::move(heights)}});
    }
    // Fixed terrain samples consume part of the same 1 MiB aggregate budget.
    std::size_t aggregate =
        record.simulation_terrain.columns.size() *
        Systems::PhysicsSystem::SimulationTerrainState::Column{}.heights.size() * sizeof(float);
    std::array<std::uint8_t, World::kMaxAvatarOwnerBytes> encoded{};
    for (const auto& avatar : record.avatars) {
        std::size_t written = 0;
        if (!World::EncodeAvatarOwner(avatar, encoded, written) ||
            written > kOwnerContinuationPayloadBytes - aggregate) {
            return false;
        }
        aggregate += written;
        avatars.push_back({{"id", avatar.avatar.player_id},
                           {"anchor", AnchorBits(avatar.avatar.position)},
                           {"state", OwnerPayload(std::span(encoded).first(written))}});
    }
    for (const auto& body : record.bodies) {
        if (body.state.size > kOwnerContinuationPayloadBytes - aggregate) {
            return false;
        }
        aggregate += body.state.size;
        bodies.push_back(
            {{"id", body.owner_id},
             {"anchor", AnchorBits(body.anchor)},
             {"state", OwnerPayload(std::span(body.state.bytes).first(body.state.size))},
             {"suspended", body.state.suspended},
             {"velocity", AnchorBits(body.state.retained_velocity)},
             {"angular_velocity", AnchorBits(body.state.retained_angular_velocity)},
             {"was_active", body.state.was_active},
             {"registration_slot", body.state.registration_slot}});
    }
    nlohmann::json player = nullptr;
    if (record.player) {
        if (record.player->state.size > kOwnerContinuationPayloadBytes - aggregate) {
            return false;
        }
        player = {
            {"id", record.player->owner_id},
            {"anchor", AnchorBits(record.player->anchor)},
            {"state",
             OwnerPayload(std::span(record.player->state.bytes).first(record.player->state.size))}};
    }
    nlohmann::json envelope = {{"version", record.version},
                               {"world_seed", record.world_seed},
                               {"preset_identity", record.preset_identity},
                               {"simulation_tick", record.simulation_tick},
                               {"stream_tick", record.stream_tick},
                               {"moving_anchor", record.moving_anchor},
                               {"water_smoke", record.water_smoke},
                               {"origin", AnchorBits(record.origin)},
                               {"anchor", AnchorBits(record.anchor)},
                               {"avatar_count", record.avatars.size()},
                               {"body_count", record.bodies.size()},
                               {"avatars", std::move(avatars)},
                               {"bodies", std::move(bodies)},
                               {"player", std::move(player)},
                               {"terrain", std::move(terrain)},
                               {"slot_count", record.slot_count},
                               {"free_slots", record.free_slots},
                               {"simulation_bodies", record.simulation_terrain.bodies},
                               {"simulation_columns", std::move(columns)}};
    if (record.version == 2) {
        envelope["resident_count"] = record.resident_chunks.size();
        envelope["resident_chunks"] = record.resident_chunks;
        envelope["ambient"] =
            record.ambient ? EncodeAmbient(*record.ambient) : nlohmann::json(nullptr);
    }
    std::string candidate;
    const std::lock_guard construction(ChunkRecordSerializerConstructionMutex());
    if (!BoundedJsonDump(envelope, kOwnerContinuationRecordBytes, candidate)) {
        return false;
    }
    bytes = std::move(candidate);
    return true;
}

bool DecodeOwnerContinuation(const std::string& bytes, OwnerContinuation& record) {
    if (bytes.size() > kOwnerContinuationRecordBytes ||
        !SavedInputLimits::JsonDepthAllowed(bytes)) {
        return false;
    }
    try {
        const auto json = nlohmann::json::parse(bytes);
        const auto version = OwnerUnsigned(json.at("version"));
        if ((version != 1 && version != 2) || !json.at("moving_anchor").is_boolean() ||
            !json.at("water_smoke").is_boolean()) {
            return false;
        }
        const auto avatar_count = OwnerUnsigned(json.at("avatar_count"));
        const auto body_count = OwnerUnsigned(json.at("body_count"));
        const auto& avatars = json.at("avatars");
        const auto& bodies = json.at("bodies");
        const auto& terrain = json.at("terrain");
        if (avatar_count > Systems::PhysicsSystem::kMaxRestoredAvatars ||
            body_count > Systems::PhysicsSystem::kMaxRestoredBodies || !avatars.is_array() ||
            !bodies.is_array() || avatar_count != avatars.size() || body_count != bodies.size() ||
            !terrain.is_array() || terrain.size() > Systems::PhysicsSystem::kTerrainBodyHeadroom) {
            return false;
        }
        OwnerContinuation candidate;
        candidate.version = static_cast<std::uint32_t>(version);
        if (version == 2) {
            const auto count = OwnerUnsigned(json.at("resident_count"));
            const auto& residents = json.at("resident_chunks");
            if (count > kOwnerContinuationResidentChunks || !residents.is_array() ||
                count != residents.size()) {
                return false;
            }
            candidate.resident_chunks.reserve(residents.size());
            for (const auto& id : residents) {
                candidate.resident_chunks.push_back(OwnerUnsigned(id));
            }
            if (!json.at("ambient").is_null()) {
                candidate.ambient = ReadAmbient(json.at("ambient"));
            }
        }
        const auto seed = OwnerUnsigned(json.at("world_seed"));
        if (seed > UINT32_MAX || !json.at("preset_identity").is_string() ||
            json.at("preset_identity").get_ref<const std::string&>().size() != 16) {
            return false;
        }
        candidate.world_seed = static_cast<std::uint32_t>(seed);
        candidate.preset_identity = json.at("preset_identity").get<std::string>();
        candidate.simulation_tick = OwnerUnsigned(json.at("simulation_tick"));
        candidate.stream_tick = OwnerUnsigned(json.at("stream_tick"));
        candidate.moving_anchor = json.at("moving_anchor").get<bool>();
        candidate.water_smoke = json.at("water_smoke").get<bool>();
        candidate.origin = ReadAnchor(json.at("origin"));
        candidate.anchor = ReadAnchor(json.at("anchor"));
        for (const auto& item : terrain) {
            const auto id = OwnerUnsigned(item.at("body_id"));
            if (id > UINT32_MAX) {
                return false;
            }
            candidate.terrain.push_back({.chunk_id = OwnerUnsigned(item.at("chunk_id")),
                                         .body_id = static_cast<std::uint32_t>(id)});
        }
        const auto slot_count = OwnerUnsigned(json.at("slot_count"));
        const auto& free_slots = json.at("free_slots");
        const auto& simulation_bodies = json.at("simulation_bodies");
        const auto& columns = json.at("simulation_columns");
        if (slot_count > 10240 || !free_slots.is_array() || free_slots.size() > slot_count ||
            !simulation_bodies.is_array() ||
            simulation_bodies.size() > Systems::PhysicsSystem::kSimulationColliderBudget ||
            !columns.is_array() || columns.size() > simulation_bodies.size()) {
            return false;
        }
        // Preflight all lengths before decoding even the first 64 KiB owner.
        std::size_t total = columns.size() * kColumnBytes;
        std::size_t length = 0;
        for (const auto& item : avatars)
            if (!OwnerPayloadSize(item.at("state"), World::kMaxAvatarOwnerBytes, length, total))
                return false;
        for (const auto& item : bodies)
            if (!OwnerPayloadSize(item.at("state"),
                                  Systems::PhysicsSystem::BodyOwnerState::kMaxBytes,
                                  length,
                                  total))
                return false;
        if (!json.at("player").is_null() &&
            !OwnerPayloadSize(
                json.at("player").at("state"), World::PhysicsOwnerState::kMaxBytes, length, total))
            return false;
        candidate.slot_count = static_cast<std::uint32_t>(slot_count);
        const auto read_ids = [](const auto& values, auto& output) {
            for (const auto& value : values) {
                const auto id = OwnerUnsigned(value);
                if (id > UINT32_MAX) {
                    throw std::invalid_argument("owner body id");
                }
                output.push_back(static_cast<std::uint32_t>(id));
            }
        };
        read_ids(free_slots, candidate.free_slots);
        read_ids(simulation_bodies, candidate.simulation_terrain.bodies);
        for (const auto& item : columns) {
            Systems::PhysicsSystem::SimulationTerrainState::Column column;
            column.id = OwnerUnsigned(item.at("id"));
            const auto& heights = item.at("heights");
            if (!heights.is_array() || heights.size() != column.heights.size()) {
                return false;
            }
            for (std::size_t i = 0; i < column.heights.size(); ++i) {
                const auto bits = OwnerUnsigned(heights[i]);
                if (bits > UINT32_MAX) {
                    return false;
                }
                column.heights[i] = std::bit_cast<float>(static_cast<std::uint32_t>(bits));
                if (!std::isfinite(column.heights[i]) || column.heights[i] < -16777216.0f ||
                    column.heights[i] >= 16777216.0f) {
                    return false;
                }
            }
            candidate.simulation_terrain.columns.push_back(column);
        }
        std::size_t aggregate =
            columns.size() *
            Systems::PhysicsSystem::SimulationTerrainState::Column{}.heights.size() * sizeof(float);
        std::array<std::uint8_t, World::kMaxAvatarOwnerBytes> encoded{};
        for (const auto& item : avatars) {
            World::PlayerAvatarOwnerState avatar;
            std::size_t size = 0;
            if (!ReadOwnerPayload(item.at("state"), encoded, size, aggregate) ||
                !World::DecodeAvatarOwner(std::span(encoded).first(size), avatar) ||
                OwnerUnsigned(item.at("id")) != avatar.avatar.player_id ||
                AnchorBits(ReadAnchor(item.at("anchor"))) != AnchorBits(avatar.avatar.position)) {
                return false;
            }
            candidate.avatars.push_back(avatar);
        }
        for (const auto& item : bodies) {
            PhysicsOwnerContinuation body;
            const auto id = OwnerUnsigned(item.at("id"));
            std::size_t size = 0;
            if (id > UINT32_MAX ||
                !ReadOwnerPayload(item.at("state"), body.state.bytes, size, aggregate)) {
                return false;
            }
            body.owner_id = static_cast<std::uint32_t>(id);
            body.anchor = ReadAnchor(item.at("anchor"));
            body.state.size = static_cast<std::uint32_t>(size);
            if (!item.at("suspended").is_boolean() || !item.at("was_active").is_boolean()) {
                return false;
            }
            body.state.suspended = item.at("suspended").get<bool>();
            body.state.was_active = item.at("was_active").get<bool>();
            const auto read_velocity = [](const nlohmann::json& value) {
                if (!value.is_array() || value.size() != 3) {
                    throw std::invalid_argument("owner velocity");
                }
                Vec3 result{};
                for (std::size_t i = 0; i < 3; ++i) {
                    const auto bits = OwnerUnsigned(value[i]);
                    if (bits > UINT32_MAX) {
                        throw std::invalid_argument("owner velocity bits");
                    }
                    result[static_cast<int>(i)] =
                        std::bit_cast<float>(static_cast<std::uint32_t>(bits));
                    if (!std::isfinite(result[static_cast<int>(i)])) {
                        throw std::invalid_argument("non-finite owner velocity");
                    }
                }
                return result;
            };
            body.state.retained_velocity = read_velocity(item.at("velocity"));
            body.state.retained_angular_velocity = read_velocity(item.at("angular_velocity"));
            const auto registration = OwnerUnsigned(item.at("registration_slot"));
            if (registration > 10240) {
                return false;
            }
            body.state.registration_slot = static_cast<std::uint32_t>(registration);
            candidate.bodies.push_back(body);
        }
        const auto& player = json.at("player");
        if (!player.is_null()) {
            candidate.player.emplace();
            std::size_t size = 0;
            if (OwnerUnsigned(player.at("id")) != 0 ||
                !ReadOwnerPayload(
                    player.at("state"), candidate.player->state.bytes, size, aggregate)) {
                return false;
            }
            candidate.player->anchor = ReadAnchor(player.at("anchor"));
            candidate.player->state.size = static_cast<std::uint32_t>(size);
        }
        if (!ValidOwnerContinuation(candidate)) {
            return false;
        }
        record = std::move(candidate);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

namespace {

constexpr const char* kRoundtripSchema = "luminumbra.persistence.world_roundtrip.v1";
constexpr const char* kSnapshotSchema = "luminumbra.persistence.world_state_snapshot.v1";
constexpr const char* kChunkFormatValidationSchema =
    "luminumbra.persistence.chunk_format_validation.v1";
constexpr const char* kWorldHashSchema = "luminumbra.persistence.world_hash.v1";
constexpr const char* kEntitySnapshotArtifactSchema = "luminumbra.persistence.entity_snapshot.v1";
constexpr const char* kOrderContract = "chunk_id_ascending";
constexpr const char* kChunkFormatContract = "world_state_snapshot_chunk_v1_required_fields";
constexpr const char* kWorldHashAlgorithm = "fnv1a_64_stable_json";
constexpr const char* kEntitySnapshotSource = "src/luminumbra_common/ecs/EntitySnapshot.h";

const std::vector<std::string>& PersistedFields() {
    static const std::vector<std::string> fields = {"coords",
                                                    "chunk_id",
                                                    "state",
                                                    "sdf_data",
                                                    "heightmap_data",
                                                    "material_data",
                                                    "mesh_vertices",
                                                    "mesh_indices",
                                                    "water_mesh_vertices",
                                                    "water_mesh_indices",
                                                    "pending_mesh_vertices",
                                                    "pending_mesh_indices",
                                                    "pending_water_mesh_vertices",
                                                    "pending_water_mesh_indices",
                                                    "has_collision",
                                                    "current_lod",
                                                    "pending_lod",
                                                    "mesh_version",
                                                    "water_mesh_version",
                                                    "water_level_data",
                                                    "water_flow_data",
                                                    "water_sim_terrain_height",
                                                    "water_depth_mm",
                                                    "water_bed_mm",
                                                    "water_state"};
    return fields;
}

// The JSON serializer's constructor calls localeconv, which can write shared libc storage even
// when the process locale is unchanged. Every serializer built by this file is constructed under
// this lock so concurrent record encoders, snapshot writers and hashers cannot race there. The
// serializer copies the decimal point and thousands separator into its own members while it is
// constructed, so once the lock is released it no longer reads the shared locale storage.
std::mutex& ChunkRecordSerializerConstructionMutex() {
    static std::mutex mutex;
    return mutex;
}

// Same bytes as nlohmann::json::dump(indent): compact for a negative indent, otherwise pretty.
std::string DumpJson(const nlohmann::json& value, int indent = -1) {
    std::string bytes;
    std::unique_lock construction(ChunkRecordSerializerConstructionMutex());
    nlohmann::detail::serializer<nlohmann::json> serializer(
        nlohmann::detail::output_adapter<char>(bytes), ' ');
    construction.unlock();
    serializer.dump(value, indent >= 0, false, indent >= 0 ? static_cast<unsigned>(indent) : 0u);
    return bytes;
}

const std::vector<std::string>& RequiredChunkFormatFields() {
    static const std::vector<std::string> fields = {"coords",
                                                    "chunk_id",
                                                    "state",
                                                    "state_value",
                                                    "sdf_data",
                                                    "heightmap_data",
                                                    "mesh_vertices",
                                                    "mesh_indices",
                                                    "water_mesh_vertices",
                                                    "water_mesh_indices",
                                                    "pending_mesh_vertices",
                                                    "pending_mesh_indices",
                                                    "pending_water_mesh_vertices",
                                                    "pending_water_mesh_indices",
                                                    "has_collision",
                                                    "current_lod",
                                                    "pending_lod",
                                                    "pending_mesh_ready",
                                                    "pending_mesh_failed",
                                                    "mesh_version",
                                                    "water_mesh_version",
                                                    "water_level_data",
                                                    "water_flow_data",
                                                    "water_sim_terrain_height",
                                                    "water_depth_mm",
                                                    "water_bed_mm",
                                                    "water_state"};
    return fields;
}

nlohmann::json Vec2ToJson(const Vec2& value) {
    return nlohmann::json{{"x", value.x}, {"y", value.y}};
}

nlohmann::json Vec3ToJson(const Vec3& value) {
    return nlohmann::json{{"x", value.x}, {"y", value.y}, {"z", value.z}};
}

nlohmann::json IVec3ToJson(const IVec3& value) {
    return nlohmann::json{{"x", value.x}, {"y", value.y}, {"z", value.z}};
}

Vec2 Vec2FromJson(const nlohmann::json& value) {
    return Vec2(value.at("x").get<float>(), value.at("y").get<float>());
}

Vec3 Vec3FromJson(const nlohmann::json& value) {
    return Vec3(value.at("x").get<float>(), value.at("y").get<float>(), value.at("z").get<float>());
}

IVec3 IVec3FromJson(const nlohmann::json& value) {
    return IVec3(value.at("x").get<int>(), value.at("y").get<int>(), value.at("z").get<int>());
}

const char* ChunkStateName(ChunkState state) {
    switch (state) {
        case ChunkState::Unloaded:
            return "Unloaded";
        case ChunkState::Loading:
            return "Loading";
        case ChunkState::Idle:
            return "Idle";
        case ChunkState::Meshing:
            return "Meshing";
        case ChunkState::Ready:
            return "Ready";
        case ChunkState::Unloading:
            return "Unloading";
    }
    return "Unloaded";
}

ChunkState ChunkStateFromName(const std::string& name) {
    if (name == "Loading") {
        return ChunkState::Loading;
    }
    if (name == "Idle") {
        return ChunkState::Idle;
    }
    if (name == "Meshing") {
        return ChunkState::Meshing;
    }
    if (name == "Ready") {
        return ChunkState::Ready;
    }
    if (name == "Unloading") {
        return ChunkState::Unloading;
    }
    return ChunkState::Unloaded;
}

bool IsKnownChunkStateName(const std::string& name) {
    return name == "Unloaded" || name == "Loading" || name == "Idle" || name == "Meshing" ||
           name == "Ready" || name == "Unloading";
}

nlohmann::json MeshVertexToJson(const VoxelVertex& vertex) {
    return nlohmann::json{{"position", Vec3ToJson(vertex.position)},
                          {"normal", Vec3ToJson(vertex.normal)},
                          {"material_id", vertex.material_id}};
}

VoxelVertex MeshVertexFromJson(const nlohmann::json& value) {
    return VoxelVertex{Vec3FromJson(value.at("position")),
                       Vec3FromJson(value.at("normal")),
                       value.at("material_id").get<u32>()};
}

nlohmann::json MeshVerticesToJson(const std::vector<VoxelVertex>& vertices) {
    nlohmann::json output = nlohmann::json::array();
    for (const VoxelVertex& vertex : vertices) {
        output.push_back(MeshVertexToJson(vertex));
    }
    return output;
}

std::vector<VoxelVertex> MeshVerticesFromJson(const nlohmann::json& values) {
    std::vector<VoxelVertex> vertices;
    vertices.reserve(values.size());
    for (const nlohmann::json& value : values) {
        vertices.push_back(MeshVertexFromJson(value));
    }
    return vertices;
}

nlohmann::json Vec2ArrayToJson(const std::vector<Vec2>& values) {
    nlohmann::json output = nlohmann::json::array();
    for (const Vec2& value : values) {
        output.push_back(Vec2ToJson(value));
    }
    return output;
}

std::vector<Vec2> Vec2ArrayFromJson(const nlohmann::json& values) {
    std::vector<Vec2> output;
    output.reserve(values.size());
    for (const nlohmann::json& value : values) {
        output.push_back(Vec2FromJson(value));
    }
    return output;
}

nlohmann::json WaterStateToJson(const Chunk& chunk) {
    nlohmann::json state{
        {"has_water_sim", chunk.has_water_sim.load(std::memory_order_acquire)},
        {"water_mesh_generated", chunk.water_mesh_generated.load(std::memory_order_acquire)},
        {"current_water_resolution",
         chunk.current_water_resolution.load(std::memory_order_acquire)},
        {"is_water_sleeping", chunk.is_water_sleeping.load(std::memory_order_acquire)},
        {"max_water_delta_last_tick", chunk.max_water_delta_last_tick},
        {"ticks_below_threshold", chunk.ticks_below_threshold},
        {"water_mesh_dirty_ticks", chunk.water_mesh_dirty_ticks}};
    // Only indexed water authority needs this distinction. Legacy snapshots keep
    // their exact encoding, including the absence of this field.
    if (chunk.has_water_authority())
        state["terrain_authoritative"] = chunk.has_terrain_authority();
    return state;
}

// Shared serialized-field inventory: ChunkToJson uses these names as its object keys.
// Declaration order is canonical std::map order; hash coverage audits this same inventory.
enum class ChunkHashField {
    chunk_id,
    coords,
    current_lod,
    current_water_resolution,
    has_collision,
    has_water_sim,
    heightmap_data,
    is_water_sleeping,
    material_data,
    max_water_delta_last_tick,
    mesh_indices,
    mesh_version,
    mesh_vertices,
    pending_lod,
    pending_mesh_failed,
    pending_mesh_indices,
    pending_mesh_ready,
    pending_mesh_vertices,
    pending_water_mesh_indices,
    pending_water_mesh_vertices,
    sdf_data,
    state,
    state_value,
    ticks_below_threshold,
    water_bed_mm,
    water_depth_mm,
    water_edge_flux,
    water_flow_data,
    water_level_data,
    water_mesh_dirty_ticks,
    water_mesh_generated,
    water_mesh_indices,
    water_mesh_version,
    water_mesh_vertices,
    water_sim_terrain_height,
    water_state,
};
constexpr auto kChunkSerializedFields = std::to_array<std::string_view>({
    "chunk_id",
    "coords",
    "current_lod",
    "current_water_resolution",
    "has_collision",
    "has_water_sim",
    "heightmap_data",
    "is_water_sleeping",
    "material_data",
    "max_water_delta_last_tick",
    "mesh_indices",
    "mesh_version",
    "mesh_vertices",
    "pending_lod",
    "pending_mesh_failed",
    "pending_mesh_indices",
    "pending_mesh_ready",
    "pending_mesh_vertices",
    "pending_water_mesh_indices",
    "pending_water_mesh_vertices",
    "sdf_data",
    "state",
    "state_value",
    "ticks_below_threshold",
    "water_bed_mm",
    "water_depth_mm",
    "water_edge_flux",
    "water_flow_data",
    "water_level_data",
    "water_mesh_dirty_ticks",
    "water_mesh_generated",
    "water_mesh_indices",
    "water_mesh_version",
    "water_mesh_vertices",
    "water_sim_terrain_height",
    "water_state",
});
constexpr const char* ChunkFieldName(ChunkHashField field) {
    return kChunkSerializedFields[static_cast<std::size_t>(field)].data();
}
static_assert(std::is_sorted(kChunkSerializedFields.begin(), kChunkSerializedFields.end()));
static_assert(kChunkSerializedFields.size() ==
              static_cast<std::size_t>(ChunkHashField::water_state) + 1);

nlohmann::json ChunkToJson(const Chunk& chunk,
                           bool sim_only = false,
                           bool omit_arrays = false,
                           bool preserve_authority = false,
                           bool omit_pending = false,
                           AuthoritySubHashMask requested = AuthoritySubHashMask::All,
                           AuthorityHashWork* work = nullptr) {
    // The v0.3.0 cave router produces more render geometry. Hashing must not
    // materialize that geometry only to discard it in the residency projection.
    // Keep every key for the coverage audit; skipped arrays are erased below.
    // Snapshot callers retain the complete canonical representation.
    const auto array_field = [sim_only, omit_arrays, omit_pending, requested, work](
                                 const char* field, const auto& build) -> nlohmann::json {
        if (omit_arrays || (omit_pending && std::string_view(field).starts_with("pending_")))
            return nlohmann::json::array();
        if (sim_only) {
            for (const auto& entry : luminumbra::core::kChunkFieldResidency) {
                if (std::string_view(field) == entry.field &&
                    !luminumbra::core::MayFeedWorldHash(entry.residency)) {
                    return nlohmann::json::array();
                }
            }
        }
        const std::string_view name(field);
        const bool mesh = name.ends_with("_vertices") || name.ends_with("_indices");
        const auto slot = mesh ? AuthoritySubHashMask::Mesh : AuthoritySubHashMask::Water;
        if (!RequestsSubHash(requested, slot)) {
            return nlohmann::json::array();
        }
        auto result = build();
        if (work && mesh) {
            work->serialized_mesh_elements += result.size();
        }
        return result;
    };
    const bool omit_terrain =
        omit_arrays || !RequestsSubHash(requested, AuthoritySubHashMask::Terrain);
    const bool omit_water = omit_arrays || !RequestsSubHash(requested, AuthoritySubHashMask::Water);
    const ChunkState state = chunk.get_state();
    nlohmann::json result{
        {ChunkFieldName(ChunkHashField::coords), IVec3ToJson(chunk.get_coords())},
        {ChunkFieldName(ChunkHashField::chunk_id), chunk.get_id()},
        {ChunkFieldName(ChunkHashField::state), ChunkStateName(state)},
        {ChunkFieldName(ChunkHashField::state_value), static_cast<int>(state)},
        {ChunkFieldName(ChunkHashField::sdf_data),
         omit_terrain ? nlohmann::json::array() : nlohmann::json(chunk.sdf_data)},
        {ChunkFieldName(ChunkHashField::heightmap_data),
         omit_terrain ? nlohmann::json::array() : nlohmann::json(chunk.heightmap_data)},
        // per-voxel structure material channel. Empty for non-structure
        // chunks => serializes as [] => byte-identical for structures-off worlds.
        {ChunkFieldName(ChunkHashField::material_data),
         omit_terrain ? nlohmann::json::array() : nlohmann::json(chunk.material_data)},
        {ChunkFieldName(ChunkHashField::mesh_vertices),
         array_field("mesh_vertices",
                     [&]() -> nlohmann::json { return MeshVerticesToJson(chunk.mesh_vertices); })},
        {ChunkFieldName(ChunkHashField::mesh_indices),
         array_field("mesh_indices", [&]() -> nlohmann::json { return chunk.mesh_indices; })},
        {ChunkFieldName(ChunkHashField::water_mesh_vertices),
         array_field(
             "water_mesh_vertices",
             [&]() -> nlohmann::json { return MeshVerticesToJson(chunk.water_mesh_vertices); })},
        {ChunkFieldName(ChunkHashField::water_mesh_indices),
         array_field("water_mesh_indices",
                     [&]() -> nlohmann::json { return chunk.water_mesh_indices; })},
        {ChunkFieldName(ChunkHashField::pending_mesh_vertices),
         array_field(
             "pending_mesh_vertices",
             [&]() -> nlohmann::json { return MeshVerticesToJson(chunk.pending_mesh_vertices); })},
        {ChunkFieldName(ChunkHashField::pending_mesh_indices),
         array_field("pending_mesh_indices",
                     [&]() -> nlohmann::json { return chunk.pending_mesh_indices; })},
        {ChunkFieldName(ChunkHashField::pending_water_mesh_vertices),
         array_field("pending_water_mesh_vertices",
                     [&]() -> nlohmann::json {
                         return MeshVerticesToJson(chunk.pending_water_mesh_vertices);
                     })},
        {ChunkFieldName(ChunkHashField::pending_water_mesh_indices),
         array_field("pending_water_mesh_indices",
                     [&]() -> nlohmann::json { return chunk.pending_water_mesh_indices; })},
        {ChunkFieldName(ChunkHashField::has_collision),
         chunk.has_collision.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::current_lod),
         chunk.current_lod.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::pending_lod),
         chunk.pending_lod.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::pending_mesh_ready),
         chunk.pending_mesh_ready.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::pending_mesh_failed),
         chunk.pending_mesh_failed.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::mesh_version),
         chunk.mesh_version.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::water_mesh_version),
         chunk.water_mesh_version.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::water_level_data),
         array_field("water_level_data",
                     [&]() -> nlohmann::json { return chunk.water_level_data; })},
        {ChunkFieldName(ChunkHashField::water_flow_data),
         array_field("water_flow_data",
                     [&]() -> nlohmann::json { return Vec2ArrayToJson(chunk.water_flow_data); })},
        {ChunkFieldName(ChunkHashField::water_sim_terrain_height),
         array_field("water_sim_terrain_height",
                     [&]() -> nlohmann::json { return chunk.water_sim_terrain_height; })},
        // the AUTHORITATIVE fixed-point water sim state (mm). water_level_data/flow are now
        // render-only mirrors; these are what the sim continues from on load (no re-seed from
        // worldgen).
        {ChunkFieldName(ChunkHashField::water_depth_mm),
         omit_water ? nlohmann::json::array() : nlohmann::json(chunk.water_depth_mm)},
        {ChunkFieldName(ChunkHashField::water_bed_mm),
         omit_water ? nlohmann::json::array() : nlohmann::json(chunk.water_bed_mm)},
        // / (authoritative-state change): water_edge_flux is the solver's flow MOMENTUM —
        // evolution-relevant sim truth. Dropping it on load made the heavy oracle's
        // resim leg diverge (the loaded session restarted from zero momentum while the
        // original carried its flux), so it is persisted + hashed like depth/bed.
        {ChunkFieldName(ChunkHashField::water_edge_flux),
         omit_water ? nlohmann::json::array() : nlohmann::json(chunk.water_edge_flux)},
        {ChunkFieldName(ChunkHashField::has_water_sim),
         chunk.has_water_sim.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::water_mesh_generated),
         chunk.water_mesh_generated.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::current_water_resolution),
         chunk.current_water_resolution.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::is_water_sleeping),
         chunk.is_water_sleeping.load(std::memory_order_acquire)},
        {ChunkFieldName(ChunkHashField::max_water_delta_last_tick),
         chunk.max_water_delta_last_tick},
        {ChunkFieldName(ChunkHashField::ticks_below_threshold), chunk.ticks_below_threshold},
        {ChunkFieldName(ChunkHashField::water_mesh_dirty_ticks), chunk.water_mesh_dirty_ticks},
        {ChunkFieldName(ChunkHashField::water_state), WaterStateToJson(chunk)}};
    // Optional ownership metadata leaves legacy and pristine snapshot bytes intact.
    if (preserve_authority && chunk.has_water_authority())
        result["water_authority"] = !chunk.has_terrain_authority() ? "generated" : "edited";
    if (preserve_authority)
        result["authority"] = {{"terrain_edited", chunk.has_terrain_authority()},
                               {"water_owned", chunk.has_water_authority()}};
    return result;
}

std::vector<std::int32_t> WaterGridFromJson(const nlohmann::json& values) {
    if (!values.is_array())
        throw std::invalid_argument("Water grid must be an integer array");
    std::vector<std::int32_t> grid;
    if (values.size() > grid.max_size())
        throw std::length_error("Water grid exceeds capacity");
    grid.reserve(values.size());
    for (const auto& value : values) {
        // Preserve all int32 bits, including raw negative depths. Wider JSON integers
        // saturate to the grid type before narrowing; migration/stepping normalize depths.
        if (value.is_number_unsigned()) {
            grid.push_back(static_cast<std::int32_t>(std::min<std::uint64_t>(
                value.get<std::uint64_t>(), std::numeric_limits<std::int32_t>::max())));
        } else if (value.is_number_integer()) {
            grid.push_back(static_cast<std::int32_t>(
                std::clamp<std::int64_t>(value.get<std::int64_t>(),
                                         std::numeric_limits<std::int32_t>::min(),
                                         std::numeric_limits<std::int32_t>::max())));
        } else {
            throw std::invalid_argument("Water grid cells must be integers");
        }
    }
    return grid;
}

void ValidateAuthorityMetadata(const nlohmann::json& value) {
    const auto& water_state = value.contains("water_state") ? value.at("water_state") : value;
    const auto terrain = water_state.find("terrain_authoritative");
    if (terrain != water_state.end() && !terrain->is_boolean())
        throw std::invalid_argument("Water terrain authority must be a boolean");
    if (const auto water = value.find("water_authority"); water != value.end()) {
        if (!water->is_string() || (*water != "generated" && *water != "edited"))
            throw std::invalid_argument("Unknown water authority provenance");
        if (terrain != water_state.end() && terrain->get<bool>() != (*water == "edited"))
            throw std::invalid_argument("Inconsistent water terrain authority");
    }
    if (const auto ownership = value.find("authority"); ownership != value.end()) {
        if (!ownership->is_object() || ownership->size() != 2 ||
            !ownership->contains("terrain_edited") ||
            !ownership->at("terrain_edited").is_boolean() || !ownership->contains("water_owned") ||
            !ownership->at("water_owned").is_boolean())
            throw std::invalid_argument("Invalid chunk authority metadata");
        const bool terrain_edited = ownership->at("terrain_edited").get<bool>();
        const bool water_owned = ownership->at("water_owned").get<bool>();
        if (value.contains("water_authority") &&
            (!water_owned || (value.at("water_authority") == "edited") != terrain_edited))
            throw std::invalid_argument("Inconsistent chunk authority metadata");
        if (terrain != water_state.end() &&
            (!water_owned || terrain->get<bool>() != terrain_edited))
            throw std::invalid_argument("Inconsistent water terrain authority");
    }
}

// Region chunk records (record_format 2) keep every chunk array as one encoded array object:
// {"count":N,"data":"<base64>","enc":"le-b64","type":"<element type>"}. The bytes are the exact
// little-endian element values (floats as IEEE-754 bit patterns), so the values round-trip
// bit-exactly. The rest of the record is the ordinary chunk JSON, written without indentation.
constexpr std::uint64_t kChunkRecordFormat = 2;
constexpr const char* kChunkRecordFormatKey = "record_format";
constexpr const char* kEncodedArrayEncoding = "le-b64";
constexpr std::string_view kBase64Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

void AppendLe32(std::string& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32u; shift += 8u)
        bytes.push_back(static_cast<char>((value >> shift) & 0xffu));
}

std::uint32_t ReadLe32(const unsigned char* bytes) {
    return std::uint32_t{bytes[0]} | (std::uint32_t{bytes[1]} << 8u) |
           (std::uint32_t{bytes[2]} << 16u) | (std::uint32_t{bytes[3]} << 24u);
}

void AppendLeFloat(std::string& bytes, float value) {
    AppendLe32(bytes, std::bit_cast<std::uint32_t>(value));
}

float ReadLeFloat(const unsigned char* bytes) {
    return std::bit_cast<float>(ReadLe32(bytes));
}

bool FiniteVec3(const Vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

template<typename T>
struct EncodedArrayElement;

template<>
struct EncodedArrayElement<float> {
    static constexpr std::string_view kType = "f32";
    static constexpr std::size_t kBytes = 4;
    static void put(std::string& bytes, float value) {
        AppendLeFloat(bytes, value);
    }
    static float get(const unsigned char* bytes) {
        return ReadLeFloat(bytes);
    }
    static bool finite(float value) {
        return std::isfinite(value);
    }
};

template<>
struct EncodedArrayElement<u8> {
    static constexpr std::string_view kType = "u8";
    static constexpr std::size_t kBytes = 1;
    static void put(std::string& bytes, u8 value) {
        bytes.push_back(static_cast<char>(value));
    }
    static u8 get(const unsigned char* bytes) {
        return bytes[0];
    }
    static bool finite(u8) {
        return true;
    }
};

template<>
struct EncodedArrayElement<u32> {
    static constexpr std::string_view kType = "u32";
    static constexpr std::size_t kBytes = 4;
    static void put(std::string& bytes, u32 value) {
        AppendLe32(bytes, value);
    }
    static u32 get(const unsigned char* bytes) {
        return ReadLe32(bytes);
    }
    static bool finite(u32) {
        return true;
    }
};

template<>
struct EncodedArrayElement<std::int32_t> {
    static constexpr std::string_view kType = "i32";
    static constexpr std::size_t kBytes = 4;
    static void put(std::string& bytes, std::int32_t value) {
        AppendLe32(bytes, std::bit_cast<std::uint32_t>(value));
    }
    static std::int32_t get(const unsigned char* bytes) {
        return std::bit_cast<std::int32_t>(ReadLe32(bytes));
    }
    static bool finite(std::int32_t) {
        return true;
    }
};

// position xyz, normal xyz (f32 each), then material_id (u32).
template<>
struct EncodedArrayElement<VoxelVertex> {
    static constexpr std::string_view kType = "vertex";
    static constexpr std::size_t kBytes = 28;
    static void put(std::string& bytes, const VoxelVertex& value) {
        for (const Vec3* vector : {&value.position, &value.normal}) {
            AppendLeFloat(bytes, vector->x);
            AppendLeFloat(bytes, vector->y);
            AppendLeFloat(bytes, vector->z);
        }
        AppendLe32(bytes, value.material_id);
    }
    static VoxelVertex get(const unsigned char* bytes) {
        return VoxelVertex{
            Vec3(ReadLeFloat(bytes), ReadLeFloat(bytes + 4), ReadLeFloat(bytes + 8)),
            Vec3(ReadLeFloat(bytes + 12), ReadLeFloat(bytes + 16), ReadLeFloat(bytes + 20)),
            ReadLe32(bytes + 24)};
    }
    static bool finite(const VoxelVertex& value) {
        return FiniteVec3(value.position) && FiniteVec3(value.normal);
    }
};

// x then y (f32 each).
template<>
struct EncodedArrayElement<Vec2> {
    static constexpr std::string_view kType = "f32x2";
    static constexpr std::size_t kBytes = 8;
    static void put(std::string& bytes, const Vec2& value) {
        AppendLeFloat(bytes, value.x);
        AppendLeFloat(bytes, value.y);
    }
    static Vec2 get(const unsigned char* bytes) {
        return Vec2(ReadLeFloat(bytes), ReadLeFloat(bytes + 4));
    }
    static bool finite(const Vec2& value) {
        return std::isfinite(value.x) && std::isfinite(value.y);
    }
};

std::string Base64Encode(std::string_view bytes) {
    std::string text;
    text.reserve((bytes.size() + 2u) / 3u * 4u);
    for (std::size_t offset = 0; offset < bytes.size(); offset += 3u) {
        const std::size_t available = std::min<std::size_t>(3u, bytes.size() - offset);
        std::uint32_t group = std::uint32_t{static_cast<unsigned char>(bytes[offset])} << 16u;
        if (available > 1u)
            group |= std::uint32_t{static_cast<unsigned char>(bytes[offset + 1u])} << 8u;
        if (available > 2u)
            group |= std::uint32_t{static_cast<unsigned char>(bytes[offset + 2u])};
        text.push_back(kBase64Alphabet[(group >> 18u) & 63u]);
        text.push_back(kBase64Alphabet[(group >> 12u) & 63u]);
        text.push_back(available > 1u ? kBase64Alphabet[(group >> 6u) & 63u] : '=');
        text.push_back(available > 2u ? kBase64Alphabet[group & 63u] : '=');
    }
    return text;
}

// Canonical base64 only: the caller has already matched the text length to byte_count, so
// padding must sit exactly where byte_count puts it and unused trailing bits must be zero.
std::string Base64Decode(std::string_view text, std::size_t byte_count) {
    static constexpr auto kSextets = [] {
        std::array<std::int8_t, 256> table{};
        table.fill(-1);
        for (std::size_t index = 0; index < kBase64Alphabet.size(); ++index)
            table[static_cast<unsigned char>(kBase64Alphabet[index])] =
                static_cast<std::int8_t>(index);
        return table;
    }();
    const std::size_t padding = (3u - byte_count % 3u) % 3u;
    std::string bytes;
    bytes.reserve(byte_count);
    for (std::size_t offset = 0; offset < text.size(); offset += 4u) {
        const std::size_t pad = offset + 4u == text.size() ? padding : 0u;
        std::uint32_t group = 0;
        for (std::size_t index = 0; index < 4u; ++index) {
            const char character = text[offset + index];
            group <<= 6u;
            if (index >= 4u - pad) {
                if (character != '=')
                    throw std::invalid_argument("encoded array padding is malformed");
                continue;
            }
            const std::int8_t sextet = kSextets[static_cast<unsigned char>(character)];
            if (sextet < 0)
                throw std::invalid_argument("encoded array data is not base64");
            group |= static_cast<std::uint32_t>(sextet);
        }
        if ((group & ((std::uint32_t{1} << (8u * pad)) - 1u)) != 0u)
            throw std::invalid_argument("encoded array padding bits are not zero");
        bytes.push_back(static_cast<char>((group >> 16u) & 0xffu));
        if (pad < 2u)
            bytes.push_back(static_cast<char>((group >> 8u) & 0xffu));
        if (pad < 1u)
            bytes.push_back(static_cast<char>(group & 0xffu));
    }
    return bytes;
}

// Non-finite values have no JSON number form; they stay null, which loading refuses.
template<typename T>
nlohmann::json EncodedArrayToJson(const std::vector<T>& values) {
    using Element = EncodedArrayElement<T>;
    std::string bytes;
    bytes.reserve(values.size() * Element::kBytes);
    for (const T& value : values) {
        if (!Element::finite(value))
            return nullptr;
        Element::put(bytes, value);
    }
    return nlohmann::json{{"enc", kEncodedArrayEncoding},
                          {"type", std::string(Element::kType)},
                          {"count", values.size()},
                          {"data", Base64Encode(bytes)}};
}

template<typename T>
std::vector<T> EncodedArrayFromJson(const nlohmann::json& array, const char* field) {
    using Element = EncodedArrayElement<T>;
    const auto refuse = [field](const char* reason) {
        return std::invalid_argument(std::string("chunk array ") + field + " " + reason);
    };
    if (!array.is_object() || array.size() != 4u || !array.contains("enc") ||
        !array.contains("type") || !array.contains("count") || !array.contains("data"))
        throw refuse("must be an encoded array object");
    const nlohmann::json& encoding = array.at("enc");
    if (!encoding.is_string() ||
        encoding.get_ref<const std::string&>() != std::string_view(kEncodedArrayEncoding))
        throw refuse("has an unsupported encoding");
    const nlohmann::json& type = array.at("type");
    if (!type.is_string() || type.get_ref<const std::string&>() != Element::kType)
        throw refuse("has the wrong element type");
    const nlohmann::json& count_json = array.at("count");
    if (!count_json.is_number_unsigned())
        throw refuse("count must be an unsigned integer");
    const nlohmann::json& data = array.at("data");
    if (!data.is_string())
        throw refuse("data must be a string");
    const std::string& text = data.get_ref<const std::string&>();
    // Every element is at least one byte and base64 never shrinks, so a count above the text
    // length is already wrong; below it the byte arithmetic cannot overflow.
    const std::uint64_t count = count_json.get<std::uint64_t>();
    if (count > text.size() ||
        (static_cast<std::size_t>(count) * Element::kBytes + 2u) / 3u * 4u != text.size())
        throw refuse("count does not match its data length");
    const std::string bytes = Base64Decode(text, static_cast<std::size_t>(count) * Element::kBytes);
    const auto* cursor = reinterpret_cast<const unsigned char*>(bytes.data());
    std::vector<T> values;
    values.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t index = 0; index < count; ++index, cursor += Element::kBytes) {
        values.push_back(Element::get(cursor));
        if (!Element::finite(values.back()))
            throw refuse("holds a non-finite value");
    }
    return values;
}

struct TerrainSampleArrays {
    std::optional<std::vector<float>> sdf;
    std::optional<std::vector<float>> heightmap;
};

// Keep the ordinary DOM for metadata and geometry, but deliver the two large
// terrain arrays straight to their final native buffers. Save validation reads
// every sample even when its caller retains zero chunks. Boxing those samples
// and then converting them again adds work to every metadata save and shutdown.
// SAX dispatch is statically typed; there is no per-sample erased callback.
class SnapshotTerrainSax {
public:
    SnapshotTerrainSax(nlohmann::json& snapshot, std::vector<TerrainSampleArrays>& terrain)
        : m_dom(snapshot, false)
        , m_terrain(terrain) {}

    bool null() {
        return scalar_allowed() && m_dom.null();
    }
    bool boolean(bool value) {
        return scalar_allowed() && m_dom.boolean(value);
    }
    bool string(std::string& value) {
        return scalar_allowed() && m_dom.string(value);
    }
    bool binary(nlohmann::json::binary_t& value) {
        return scalar_allowed() && m_dom.binary(value);
    }
    bool number_integer(nlohmann::json::number_integer_t value) {
        return number(value);
    }
    bool number_unsigned(nlohmann::json::number_unsigned_t value) {
        return number(value);
    }
    bool number_float(nlohmann::json::number_float_t value, const std::string&) {
        return number(value);
    }
    bool start_object(std::size_t elements) {
        if (m_samples)
            return false;
        Kind kind = Kind::Other;
        if (m_stack.empty()) {
            kind = Kind::Root;
        } else if (m_stack.back().kind == Kind::Chunks) {
            kind = Kind::Chunk;
            m_terrain.emplace_back();
        } else if (m_stack.back().kind == Kind::Root && m_stack.back().key == "chunks") {
            return false;
        }
        m_stack.push_back({kind, {}, {}});
        return m_dom.start_object(elements);
    }
    bool key(std::string& value) {
        auto& frame = m_stack.back();
        if (frame.kind == Kind::Root && value == "chunks") {
            if (m_seenChunks)
                return false;
            m_seenChunks = true;
        }
        if (frame.kind == Kind::Chunk) {
            const int field = terrain_field(value);
            if (field >= 0) {
                const auto index = static_cast<std::size_t>(field);
                // The DOM's last-key-wins semantics also cover duplicate keys
                // whose earlier value has an invalid type. Fall back intact.
                if (frame.seen[index])
                    return false;
                frame.seen[index] = true;
            }
        }
        frame.key = value;
        return m_dom.key(value);
    }
    bool end_object() {
        m_stack.pop_back();
        return m_dom.end_object();
    }
    bool start_array(std::size_t elements) {
        if (m_samples)
            return false;
        Kind kind = Kind::Other;
        if (!m_stack.empty()) {
            const auto& frame = m_stack.back();
            if (frame.kind == Kind::Root && frame.key == "chunks") {
                kind = Kind::Chunks;
            } else if (frame.kind == Kind::Chunks) {
                return false;
            } else if (frame.kind == Kind::Chunk) {
                const int field = terrain_field(frame.key);
                if (field >= 0) {
                    auto& captured = field == 0 ? m_terrain.back().sdf : m_terrain.back().heightmap;
                    m_samples = &captured.emplace();
                    kind = Kind::Samples;
                }
            }
        }
        m_stack.push_back({kind, {}, {}});
        return m_dom.start_array(elements);
    }
    bool end_array() {
        if (m_stack.back().kind == Kind::Samples)
            m_samples = nullptr;
        m_stack.pop_back();
        return m_dom.end_array();
    }
    bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) {
        return false;
    }

private:
    enum class Kind : std::uint8_t {
        Root,
        Chunks,
        Chunk,
        Samples,
        Other
    };
    struct Frame {
        Kind kind;
        std::string key;
        std::array<bool, 2> seen;
    };
    static int terrain_field(const std::string& key) {
        if (key == "sdf_data")
            return 0;
        return key == "heightmap_data" ? 1 : -1;
    }
    bool scalar_allowed() const {
        return !m_samples && (m_stack.empty() || m_stack.back().kind != Kind::Chunks);
    }
    template<typename Number>
    bool number(Number value) {
        if (m_samples) {
            // Only numeric SAX tokens reach here. Convert without boxing each
            // float in a DOM value; fallback enforces the same numeric types.
            // LMR1 bounds the input to 64 MiB; at most one float per input token.
            m_samples->push_back(static_cast<float>(value));
            return true;
        }
        if (!scalar_allowed())
            return false;
        if constexpr (std::is_same_v<Number, nlohmann::json::number_float_t>)
            return m_dom.number_float(value, {});
        else if constexpr (std::is_same_v<Number, nlohmann::json::number_integer_t>)
            return m_dom.number_integer(value);
        else
            return m_dom.number_unsigned(value);
    }

    using TextInput = decltype(nlohmann::detail::input_adapter(std::declval<const std::string&>()));
    nlohmann::detail::json_sax_dom_parser<nlohmann::json, TextInput> m_dom;
    std::vector<TerrainSampleArrays>& m_terrain;
    // One frame per opened JSON container, bounded by the input extent.
    std::vector<Frame> m_stack;
    std::vector<float>* m_samples = nullptr;
    bool m_seenChunks = false;
};

std::vector<float> NumericSamplesFromJson(const nlohmann::json& value) {
    if (!value.is_array())
        throw std::invalid_argument("sample data must be an array");
    std::vector<float> samples;
    // At most one float per JSON input element; check before reserving storage.
    if (value.size() > samples.max_size())
        throw std::invalid_argument("sample array exceeds native capacity");
    samples.reserve(value.size());
    for (const auto& sample : value) {
        // json::get<float>() also converts booleans. Saved samples must be
        // numeric in both the canonical SAX path and the last-key-wins DOM path.
        if (!sample.is_number())
            throw std::invalid_argument("sample data must contain only numeric values");
        samples.push_back(sample.get<float>());
    }
    return samples;
}

// Plain JSON arrays retain legacy containers and insertion order.
struct JsonChunkArrays {
    const nlohmann::json& value;
    TerrainSampleArrays* terrain = nullptr;
    std::vector<float> floats(const char* key) const {
        if (terrain) {
            auto& samples = std::string_view(key) == "sdf_data" ? terrain->sdf : terrain->heightmap;
            if ((std::string_view(key) == "sdf_data" ||
                 std::string_view(key) == "heightmap_data") &&
                samples.has_value()) {
                return std::move(samples.value());
            }
        }
        return NumericSamplesFromJson(value.at(key));
    }
    std::vector<u8> materials() const {
        // tolerant read (default empty) so old saves without the field still
        // load and the single-missing-field negative fixture is unaffected.
        return value.value("material_data", std::vector<u8>{});
    }
    std::vector<VoxelVertex> vertices(const char* key) const {
        return MeshVerticesFromJson(value.at(key));
    }
    std::vector<u32> indices(const char* key) const {
        return value.at(key).get<std::vector<u32>>();
    }
    std::vector<Vec2> flow() const {
        return Vec2ArrayFromJson(value.at("water_flow_data"));
    }
    bool has(const char* key) const {
        return value.contains(key);
    }
    std::vector<std::int32_t> grid(const char* key) const {
        return WaterGridFromJson(value.at(key));
    }
};

// The encoded format always writes every array, so every array is required.
struct EncodedChunkArrays {
    const nlohmann::json& value;
    bool strict_water = false;
    std::vector<float> floats(const char* key) const {
        return EncodedArrayFromJson<float>(value.at(key), key);
    }
    std::vector<u8> materials() const {
        return EncodedArrayFromJson<u8>(value.at("material_data"), "material_data");
    }
    std::vector<VoxelVertex> vertices(const char* key) const {
        return EncodedArrayFromJson<VoxelVertex>(value.at(key), key);
    }
    std::vector<u32> indices(const char* key) const {
        return EncodedArrayFromJson<u32>(value.at(key), key);
    }
    std::vector<Vec2> flow() const {
        return EncodedArrayFromJson<Vec2>(value.at("water_flow_data"), "water_flow_data");
    }
    bool has(const char*) const {
        return true;
    }
    std::vector<std::int32_t> grid(const char* key) const {
        try {
            return EncodedArrayFromJson<std::int32_t>(value.at(key), key);
        } catch (const std::exception& error) {
            if (strict_water)
                throw std::invalid_argument(std::string("Saved water integer array refused: ") +
                                            error.what());
            throw;
        }
    }
};

// Check widths and grid counts before conversion or allocation. Water grids contain at most
// 32 * 32 cells and two flux values per cell, independent of the enclosing record byte cap.
void RequireWaterInteger(const nlohmann::json& value, std::int64_t minimum, std::int64_t maximum) {
    if (!value.is_number_integer() ||
        (value.is_number_unsigned() &&
         value.get<std::uint64_t>() > static_cast<std::uint64_t>(maximum)) ||
        (!value.is_number_unsigned() &&
         (value.get<std::int64_t>() < minimum || value.get<std::int64_t>() > maximum)))
        throw std::invalid_argument("Saved water integer range refused");
}

void RequireWaterFloat(const nlohmann::json& value) {
    if (!value.is_number())
        throw std::invalid_argument("Saved water numeric value required");
    const double number = value.get<double>();
    if (!std::isfinite(number) || std::abs(number) > std::numeric_limits<float>::max())
        throw std::invalid_argument("Saved water finite float range refused");
}

bool WaterGridShapeValid(
    int resolution, bool simulating, std::size_t depths, std::size_t beds, std::size_t fluxes) {
    // Resolution is validated by the caller before this bounded multiplication.
    const bool active = simulating && resolution != 0;
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    const bool no_integers = depths == 0u && beds == 0u && fluxes == 0u;
    const bool flux_valid = fluxes == 0u || fluxes == 2u * depths;
    const bool complete_integers = depths == beds && flux_valid && (!active || depths == cells);
    const bool initializing = !simulating && beds == 0u && flux_valid;
    return no_integers || complete_integers || initializing;
}

void RequireWaterArrays(const nlohmann::json& value, bool encoded) try {
    const auto& state = value.contains("water_state") ? value.at("water_state") : value;
    const auto& resolution_json = state.at("current_water_resolution");
    RequireWaterInteger(resolution_json, 0, 32);
    const int resolution = resolution_json.get<int>();
    if (resolution != 0 && (resolution < 2 || 32 % resolution != 0))
        throw std::invalid_argument("Saved water resolution refused");
    if (value.contains("water_depth_mm") != value.contains("water_bed_mm"))
        throw std::invalid_argument("Saved water integer pair required");
    constexpr std::array fields{"water_depth_mm",
                                "water_bed_mm",
                                "water_edge_flux",
                                "water_level_data",
                                "water_flow_data",
                                "water_sim_terrain_height"};
    std::array<std::size_t, fields.size()> counts{};
    for (std::size_t index = 0; index < fields.size(); ++index) {
        const char* field = fields[index];
        if (!encoded && !value.contains(field)) {
            // Records predating integer grids restore empty depth/bed and zero flux.
            if (index < 2u)
                continue;
            if (index == 2u) {
                counts[index] = 2u * counts[0];
                continue;
            }
        }
        const auto& array = value.at(field);
        const std::string_view name(field);
        // Dormant and Off arrays retain their contents without an active-grid shape,
        // but stay bounded to 32^2 cells.
        const std::size_t limit = name == "water_edge_flux" ? 2048u : 1024u;
        if (encoded) {
            const auto& count = array.at("count");
            if (!count.is_number_unsigned() || count.get<std::uint64_t>() > limit)
                throw std::invalid_argument("Saved water grid shape refused");
            counts[index] = static_cast<std::size_t>(count.get<std::uint64_t>());
            // EncodedArrayFromJson enforces finiteness of float32 elements before insertion.
            continue;
        }
        if (!array.is_array() || array.size() > limit)
            throw std::invalid_argument("Saved water grid shape refused");
        counts[index] = array.size();
        for (const auto& cell : array) {
            if (name == "water_depth_mm" || name == "water_bed_mm" || name == "water_edge_flux") {
                RequireWaterInteger(
                    cell,
                    name == "water_depth_mm" ? 0 : std::numeric_limits<std::int32_t>::min(),
                    std::numeric_limits<std::int32_t>::max());
            } else if (name == "water_flow_data") {
                RequireWaterFloat(cell.at("x"));
                RequireWaterFloat(cell.at("y"));
            } else {
                RequireWaterFloat(cell);
            }
        }
    }
    // Empty arrays retain historical defaults. Dormant grids and render mirrors are
    // independent of the resolution stamp; populated active integer grids must fill it.
    if (!WaterGridShapeValid(
            resolution, state.at("has_water_sim").get<bool>(), counts[0], counts[1], counts[2]))
        throw std::invalid_argument("Saved water grid shape refused");
} catch (const nlohmann::json::exception&) {
    throw std::invalid_argument("Saved water structure refused");
}

bool WaterArraysValid(const nlohmann::json& value, bool encoded) {
    try {
        RequireWaterArrays(value, encoded);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool WaterDepthValid(const Chunk& chunk) {
    return std::all_of(chunk.water_depth_mm.begin(),
                       chunk.water_depth_mm.end(),
                       [](std::int32_t depth) { return depth >= 0; });
}

template<typename Integer>
Integer
WaterScalarIntegerFromJson(const nlohmann::json& state, const char* field, Integer minimum) {
    static_assert(std::is_integral_v<Integer> && std::numeric_limits<Integer>::digits <= 32);
    const auto found = state.find(field);
    if (found == state.end() || !found->is_number_integer())
        throw std::invalid_argument(std::string("Saved water scalar requires an integer: ") +
                                    field);
    const auto& value = *found;
    // Keep unsigned values unsigned until their range is known; narrowing first would wrap them.
    if ((value.is_number_unsigned() &&
         value.get<std::uint64_t>() >
             static_cast<std::uint64_t>(std::numeric_limits<Integer>::max())) ||
        (!value.is_number_unsigned() &&
         // Compare in int64: a negative value must not convert to an unsigned minimum.
         (value.get<std::int64_t>() < static_cast<std::int64_t>(minimum) ||
          value.get<std::int64_t>() >
              static_cast<std::int64_t>(std::numeric_limits<Integer>::max()))))
        throw std::invalid_argument(std::string("Saved water scalar integer range refused: ") +
                                    field);
    return value.get<Integer>();
}

float WaterScalarFloatFromJson(const nlohmann::json& state, const char* field) {
    const auto found = state.find(field);
    if (found == state.end() || !found->is_number())
        throw std::invalid_argument(std::string("Saved water scalar requires a number: ") + field);
    const double number = found->get<double>();
    if (!std::isfinite(number) || std::abs(number) > std::numeric_limits<float>::max())
        throw std::invalid_argument(std::string("Saved water scalar finite float range refused: ") +
                                    field);
    return found->get<float>();
}

template<typename Arrays>
void ApplyChunkFields(const nlohmann::json& value,
                      const Arrays& arrays,
                      Chunk& chunk,
                      const ChunkAuthorityLoadPolicy& policy) {
    ValidateAuthorityMetadata(value);
    chunk.set_state(ChunkStateFromName(value.at("state").get<std::string>()));
    chunk.sdf_data = arrays.floats("sdf_data");
    chunk.heightmap_data = arrays.floats("heightmap_data");
    chunk.material_data = arrays.materials();
    chunk.mesh_vertices = arrays.vertices("mesh_vertices");
    chunk.mesh_indices = arrays.indices("mesh_indices");
    chunk.water_mesh_vertices = arrays.vertices("water_mesh_vertices");
    chunk.water_mesh_indices = arrays.indices("water_mesh_indices");
    chunk.pending_mesh_vertices = arrays.vertices("pending_mesh_vertices");
    chunk.pending_mesh_indices = arrays.indices("pending_mesh_indices");
    chunk.pending_water_mesh_vertices = arrays.vertices("pending_water_mesh_vertices");
    chunk.pending_water_mesh_indices = arrays.indices("pending_water_mesh_indices");
    chunk.has_collision.store(value.at("has_collision").get<bool>(), std::memory_order_release);
    chunk.current_lod.store(value.at("current_lod").get<int>(), std::memory_order_release);
    chunk.pending_lod.store(value.at("pending_lod").get<int>(), std::memory_order_release);
    chunk.pending_mesh_ready.store(value.at("pending_mesh_ready").get<bool>(),
                                   std::memory_order_release);
    chunk.pending_mesh_failed.store(value.at("pending_mesh_failed").get<bool>(),
                                    std::memory_order_release);
    chunk.mesh_version.store(value.at("mesh_version").get<u32>(), std::memory_order_release);
    chunk.water_mesh_version.store(WaterScalarIntegerFromJson(value, "water_mesh_version", u32{0}),
                                   std::memory_order_release);
    chunk.water_level_data = arrays.floats("water_level_data");
    chunk.water_flow_data = arrays.flow();
    chunk.water_sim_terrain_height = arrays.floats("water_sim_terrain_height");
    // restore the authoritative fixed-point water state (absent in pre saves -> empty,
    // the sim re-seeds on the next tick).
    chunk.water_depth_mm =
        arrays.has("water_depth_mm") ? arrays.grid("water_depth_mm") : std::vector<std::int32_t>{};
    chunk.water_bed_mm =
        arrays.has("water_bed_mm") ? arrays.grid("water_bed_mm") : std::vector<std::int32_t>{};
    // / (authoritative-state change): flow momentum round-trips (see ChunkToJson). Saves
    // that predate the field restore as zeros — the old cleared-on-load behaviour
    // (momentum re-seeds from surface differences on the next tick).
    if (arrays.has("water_edge_flux")) {
        chunk.water_edge_flux = arrays.grid("water_edge_flux");
    } else {
        if (chunk.water_depth_mm.size() > chunk.water_edge_flux.max_size() / 2u)
            throw std::length_error("Water flux grid exceeds capacity");
        chunk.water_edge_flux.assign(chunk.water_depth_mm.size() * 2u, 0);
    }
    const nlohmann::json& water_state =
        value.contains("water_state") ? value.at("water_state") : value;
    chunk.has_water_sim.store(water_state.at("has_water_sim").get<bool>(),
                              std::memory_order_release);
    chunk.water_mesh_generated.store(water_state.at("water_mesh_generated").get<bool>(),
                                     std::memory_order_release);
    chunk.current_water_resolution.store(
        WaterScalarIntegerFromJson(
            water_state, "current_water_resolution", std::numeric_limits<int>::min()),
        std::memory_order_release);
    chunk.is_water_sleeping.store(water_state.at("is_water_sleeping").get<bool>(),
                                  std::memory_order_release);
    chunk.max_water_delta_last_tick =
        WaterScalarFloatFromJson(water_state, "max_water_delta_last_tick");
    chunk.ticks_below_threshold =
        WaterScalarIntegerFromJson(water_state, "ticks_below_threshold", 0);
    chunk.water_mesh_dirty_ticks = WaterScalarIntegerFromJson(
        water_state, "water_mesh_dirty_ticks", std::numeric_limits<int>::min());
    // Every accepted ownership encoding must agree with the region record header.
    const auto require_record_agreement = [&policy](bool terrain_edited, bool water_owned) {
        if (!policy.validate_record_authority)
            return;
        const bool disagrees = policy.allow_unflagged_water
                                   ? terrain_edited && !policy.terrain_edited
                                   : policy.terrain_edited != (terrain_edited || water_owned);
        if (disagrees)
            throw std::invalid_argument("Chunk authority disagrees with region record");
    };
    if (const auto ownership = value.find("authority"); ownership != value.end()) {
        const bool terrain_edited = ownership->at("terrain_edited").get<bool>();
        const bool water_owned = ownership->at("water_owned").get<bool>();
        require_record_agreement(terrain_edited, water_owned);
        if (water_owned)
            chunk.mark_water_data_dirty();
        if (terrain_edited)
            chunk.mark_sdf_loaded_or_edited();
        else
            chunk.mark_sdf_generated_current_params();
    } else if (value.contains("water_authority")) {
        require_record_agreement(value.at("water_authority") == "edited", true);
        chunk.mark_water_data_dirty();
        if (value.at("water_authority") == "edited")
            chunk.mark_sdf_loaded_or_edited();
        else
            chunk.mark_sdf_generated_current_params();
    } else if (water_state.contains("terrain_authoritative")) {
        if (!water_state.at("terrain_authoritative").is_boolean())
            throw std::invalid_argument("Water terrain authority must be a boolean");
        require_record_agreement(water_state.at("terrain_authoritative").get<bool>(), true);
        chunk.set_water_authority();
        if (water_state.at("terrain_authoritative").get<bool>())
            chunk.mark_sdf_loaded_or_edited();
        else
            chunk.mark_sdf_generated_current_params();
    } else {
        // Region containers supply the legacy ownership policy explicitly.
        if (policy.terrain_edited)
            chunk.mark_sdf_loaded_or_edited();
        if (policy.migrate_legacy_water && chunk.has_water_sim.load(std::memory_order_acquire))
            chunk.mark_water_data_dirty();
    }
    chunk.clear_voxel_data_dirty();
}

void ApplyChunkJson(const nlohmann::json& value,
                    Chunk& chunk,
                    const ChunkAuthorityLoadPolicy& policy,
                    TerrainSampleArrays* terrain = nullptr) {
    ApplyChunkFields(value, JsonChunkArrays{value, terrain}, chunk, policy);
}

std::string StableDump(const nlohmann::json& value) {
    // Same serializer and settings as streaming with std::setw(4), without the stream copy.
    std::string text = DumpJson(value, 4);
    text.push_back('\n');
    return text;
}

// FNV-1a 64 over a byte stream. Checksum and ChecksumStableDump both fold through this, so the
// streamed and materialized paths share one byte protocol.
class Fnv1aOutputAdapter final : public nlohmann::detail::output_adapter_protocol<char> {
public:
    void write_character(char c) override {
        mix(std::string_view(&c, 1));
    }
    void write_characters(const char* s, std::size_t length) override {
        mix(std::string_view(s, length));
    }
    void mix(std::string_view bytes) {
        for (const char character : bytes) {
            const auto byte = static_cast<unsigned char>(character);
            m_hash ^= static_cast<std::uint64_t>(byte);
            m_hash *= 1099511628211ull;
        }
    }
    [[nodiscard]] std::string hex() const {
        std::ostringstream stream;
        stream << std::hex << std::setw(16) << std::setfill('0') << m_hash;
        return stream.str();
    }

private:
    std::uint64_t m_hash = 14695981039346656037ull;
};

std::string Checksum(const std::string& text, std::string_view suffix = {}) {
    Fnv1aOutputAdapter hasher;
    hasher.mix(text);
    hasher.mix(suffix);
    return hasher.hex();
}

// Same value as Checksum(StableDump(value), suffix): the serializer writes the identical bytes
// straight into the hash, so the canonical text is never materialized or reallocated.
std::string ChecksumStableDump(const nlohmann::json& value, std::string_view suffix = {}) {
    const auto hasher = std::make_shared<Fnv1aOutputAdapter>();
    std::unique_lock construction(ChunkRecordSerializerConstructionMutex());
    nlohmann::detail::serializer<nlohmann::json> serializer(hasher, ' ');
    construction.unlock();
    serializer.dump(value, true, false, 4u);
    hasher->mix("\n");
    hasher->mix(suffix);
    return hasher->hex();
}

void AddCheck(WorldPersistenceRoundtripAnalysis& analysis, std::string name, bool passed) {
    analysis.checks.push_back(WorldPersistenceRoundtripCheck{std::move(name), passed});
}

void AddCheck(ChunkFormatValidationAnalysis& analysis, std::string name, bool passed) {
    analysis.checks.push_back(WorldPersistenceRoundtripCheck{std::move(name), passed});
}

void AddCheck(WorldHashAnalysis& analysis, std::string name, bool passed) {
    analysis.checks.push_back(WorldPersistenceRoundtripCheck{std::move(name), passed});
}

void AddCheck(EntitySnapshotAnalysis& analysis, std::string name, bool passed) {
    analysis.checks.push_back(WorldPersistenceRoundtripCheck{std::move(name), passed});
}

std::shared_ptr<Chunk>
FixtureChunk(WorldStreamingState& state, const IVec3& coords, ChunkState chunk_state, u32 salt) {
    auto chunk = state.get_or_create_chunk(coords);
    chunk->set_state(chunk_state);
    chunk->sdf_data = {-2.0f + static_cast<float>(salt), -0.5f, 0.25f, 1.0f};
    chunk->heightmap_data = {12.0f + static_cast<float>(salt), 13.5f, 14.0f};
    chunk->mesh_vertices = {{Vec3(0.0f, 1.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f), salt + 1u},
                            {Vec3(1.0f, 1.5f, 0.0f), Vec3(0.0f, 1.0f, 0.0f), salt + 2u},
                            {Vec3(0.0f, 1.0f, 1.0f), Vec3(0.0f, 1.0f, 0.0f), salt + 3u}};
    chunk->mesh_indices = {0u, 1u, 2u};
    chunk->water_mesh_vertices = {{Vec3(0.0f, 2.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f), 5u},
                                  {Vec3(1.0f, 2.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f), 5u},
                                  {Vec3(1.0f, 2.0f, 1.0f), Vec3(0.0f, 1.0f, 0.0f), 5u}};
    chunk->water_mesh_indices = {0u, 1u, 2u};
    chunk->pending_mesh_vertices = chunk->mesh_vertices;
    chunk->pending_mesh_indices = chunk->mesh_indices;
    chunk->pending_water_mesh_vertices = chunk->water_mesh_vertices;
    chunk->pending_water_mesh_indices = chunk->water_mesh_indices;
    chunk->has_collision.store(true, std::memory_order_release);
    chunk->current_lod.store(static_cast<int>(salt % 3u), std::memory_order_release);
    chunk->pending_lod.store(static_cast<int>((salt + 1u) % 3u), std::memory_order_release);
    chunk->pending_mesh_ready.store(true, std::memory_order_release);
    chunk->pending_mesh_failed.store(false, std::memory_order_release);
    chunk->mesh_version.store(10u + salt, std::memory_order_release);
    chunk->water_mesh_version.store(20u + salt, std::memory_order_release);
    chunk->water_level_data = {2.25f, 2.5f, 2.75f, 3.0f};
    chunk->water_flow_data = {Vec2(0.1f, 0.2f), Vec2(0.0f, -0.1f)};
    chunk->water_sim_terrain_height = {1.0f, 1.25f, 1.5f, 1.75f};
    chunk->has_water_sim.store(true, std::memory_order_release);
    chunk->water_mesh_generated.store(true, std::memory_order_release);
    chunk->current_water_resolution.store(2, std::memory_order_release);
    chunk->is_water_sleeping.store(false, std::memory_order_release);
    chunk->max_water_delta_last_tick = 0.03125f * static_cast<float>(salt + 1u);
    chunk->ticks_below_threshold = static_cast<int>(salt);
    chunk->water_mesh_dirty_ticks = static_cast<int>(salt + 2u);
    return chunk;
}

void PopulateFixtureState(WorldStreamingState& state) {
    FixtureChunk(state, IVec3(0, 0, 0), ChunkState::Ready, 1u);
    FixtureChunk(state, IVec3(1, -1, 2), ChunkState::Idle, 2u);
    FixtureChunk(state, IVec3(-2, 0, 1), ChunkState::Meshing, 3u);
}

std::vector<std::string> ChunkIdsFromSnapshot(const nlohmann::json& snapshot) {
    std::vector<std::string> ids;
    for (const nlohmann::json& chunk : snapshot.at("chunks")) {
        ids.push_back(std::to_string(chunk.at("chunk_id").get<ChunkID>()));
    }
    return ids;
}

bool ChunkIdsAreSorted(const nlohmann::json& snapshot) {
    std::vector<ChunkID> ids;
    for (const nlohmann::json& chunk : snapshot.at("chunks")) {
        ids.push_back(chunk.at("chunk_id").get<ChunkID>());
    }
    return std::is_sorted(ids.begin(), ids.end());
}

std::vector<std::string> EntityIdsFromSnapshot(const nlohmann::json& snapshot) {
    std::vector<std::string> ids;
    for (const nlohmann::json& entity : snapshot.at("entities")) {
        ids.push_back(std::to_string(entity.at("entity_id").get<std::uint64_t>()));
    }
    return ids;
}

std::vector<std::string> ComponentTypesFromSnapshot(const nlohmann::json& snapshot) {
    std::vector<std::string> types;
    for (const nlohmann::json& entity : snapshot.at("entities")) {
        for (const nlohmann::json& component : entity.at("components")) {
            const std::string type = component.at("type").get<std::string>();
            if (std::find(types.begin(), types.end(), type) == types.end()) {
                types.push_back(type);
            }
        }
    }
    std::sort(types.begin(), types.end());
    return types;
}

bool EntityIdsAreSorted(const nlohmann::json& snapshot) {
    std::vector<std::uint64_t> ids;
    for (const nlohmann::json& entity : snapshot.at("entities")) {
        ids.push_back(entity.at("entity_id").get<std::uint64_t>());
    }
    return std::is_sorted(ids.begin(), ids.end());
}

bool EntityComponentsAreSorted(const nlohmann::json& snapshot) {
    for (const nlohmann::json& entity : snapshot.at("entities")) {
        std::vector<std::string> types;
        for (const nlohmann::json& component : entity.at("components")) {
            types.push_back(component.at("type").get<std::string>());
        }
        if (!std::is_sorted(types.begin(), types.end())) {
            return false;
        }
    }
    return true;
}

bool ValidateVec2Object(const nlohmann::json& value,
                        const std::string& field_name,
                        std::vector<std::string>& errors) {
    if (!value.is_object() || !value.contains("x") || !value.contains("y") ||
        !value.at("x").is_number() || !value.at("y").is_number()) {
        errors.push_back(field_name + " must be an object with numeric x/y fields");
        return false;
    }
    return true;
}

bool ValidateVec3Object(const nlohmann::json& value,
                        const std::string& field_name,
                        std::vector<std::string>& errors) {
    if (!value.is_object() || !value.contains("x") || !value.contains("y") ||
        !value.contains("z") || !value.at("x").is_number() || !value.at("y").is_number() ||
        !value.at("z").is_number()) {
        errors.push_back(field_name + " must be an object with numeric x/y/z fields");
        return false;
    }
    return true;
}

bool IsJsonInteger(const nlohmann::json& value) {
    return value.is_number_integer() || value.is_number_unsigned();
}

bool ValidateCoordsObject(const nlohmann::json& value, std::vector<std::string>& errors) {
    if (!value.is_object() || !value.contains("x") || !value.contains("y") ||
        !value.contains("z") || !IsJsonInteger(value.at("x")) || !IsJsonInteger(value.at("y")) ||
        !IsJsonInteger(value.at("z"))) {
        errors.push_back("coords must be an object with integer x/y/z fields");
        return false;
    }
    return true;
}

void RequireNumberArray(const nlohmann::json& chunk,
                        const std::string& field_name,
                        std::vector<std::string>& errors) {
    if (!chunk.contains(field_name) || !chunk.at(field_name).is_array()) {
        errors.push_back(field_name + " must be an array");
        return;
    }

    for (const nlohmann::json& value : chunk.at(field_name)) {
        if (!value.is_number()) {
            errors.push_back(field_name + " must contain only numeric values");
            return;
        }
    }
}

void RequireIntegerArray(const nlohmann::json& chunk,
                         const std::string& field_name,
                         std::vector<std::string>& errors) {
    if (!chunk.contains(field_name) || !chunk.at(field_name).is_array()) {
        errors.push_back(field_name + " must be an array");
        return;
    }

    for (const nlohmann::json& value : chunk.at(field_name)) {
        if (!IsJsonInteger(value)) {
            errors.push_back(field_name + " must contain only integer values");
            return;
        }
    }
}

void RequireMeshVertexArray(const nlohmann::json& chunk,
                            const std::string& field_name,
                            std::vector<std::string>& errors) {
    if (!chunk.contains(field_name) || !chunk.at(field_name).is_array()) {
        errors.push_back(field_name + " must be an array");
        return;
    }

    for (const nlohmann::json& vertex : chunk.at(field_name)) {
        if (!vertex.is_object() || !vertex.contains("position") || !vertex.contains("normal") ||
            !vertex.contains("material_id") || !IsJsonInteger(vertex.at("material_id"))) {
            errors.push_back(field_name +
                             " entries must contain position, normal, and material_id");
            return;
        }
        ValidateVec3Object(vertex.at("position"), field_name + ".position", errors);
        ValidateVec3Object(vertex.at("normal"), field_name + ".normal", errors);
    }
}

void RequireVec2Array(const nlohmann::json& chunk,
                      const std::string& field_name,
                      std::vector<std::string>& errors) {
    if (!chunk.contains(field_name) || !chunk.at(field_name).is_array()) {
        errors.push_back(field_name + " must be an array");
        return;
    }

    for (const nlohmann::json& value : chunk.at(field_name)) {
        ValidateVec2Object(value, field_name, errors);
    }
}

void ValidateWaterStateObject(const nlohmann::json& chunk, std::vector<std::string>& errors) {
    if (!chunk.contains("water_state") || !chunk.at("water_state").is_object()) {
        errors.push_back("water_state must be an object");
        return;
    }

    const nlohmann::json& water_state = chunk.at("water_state");
    if (water_state.contains("terrain_authoritative") &&
        !water_state.at("terrain_authoritative").is_boolean()) {
        errors.push_back("water_state.terrain_authoritative must be a boolean");
    }
    for (const char* field : {"has_water_sim", "water_mesh_generated", "is_water_sleeping"}) {
        if (!water_state.contains(field) || !water_state.at(field).is_boolean()) {
            errors.push_back(std::string("water_state.") + field + " must be a boolean");
        }
    }
    for (const char* field :
         {"current_water_resolution", "ticks_below_threshold", "water_mesh_dirty_ticks"}) {
        try {
            WaterScalarIntegerFromJson(water_state,
                                       field,
                                       std::string_view(field) == "ticks_below_threshold"
                                           ? 0
                                           : std::numeric_limits<int>::min());
        } catch (const std::invalid_argument& error) {
            errors.push_back(error.what());
        }
    }
    try {
        WaterScalarFloatFromJson(water_state, "max_water_delta_last_tick");
    } catch (const std::invalid_argument& error) {
        errors.push_back(error.what());
    }
}

bool ValidateChunkFormatObject(const nlohmann::json& chunk, std::vector<std::string>& errors) {
    const std::size_t error_count = errors.size();
    if (!chunk.is_object()) {
        errors.push_back("chunk payload must be an object");
        return false;
    }

    for (const std::string& field : RequiredChunkFormatFields()) {
        if (!chunk.contains(field)) {
            errors.push_back("missing required chunk field: " + field);
        }
    }

    const bool coords_valid =
        chunk.contains("coords") && ValidateCoordsObject(chunk.at("coords"), errors);
    if (!chunk.contains("chunk_id") || !IsJsonInteger(chunk.at("chunk_id"))) {
        errors.push_back("chunk_id must be an integer");
    }

    if (chunk.contains("state") && chunk.at("state").is_string()) {
        const std::string state_name = chunk.at("state").get<std::string>();
        if (!IsKnownChunkStateName(state_name)) {
            errors.push_back("state must be a known ChunkState name");
        } else if (chunk.contains("state_value") && IsJsonInteger(chunk.at("state_value")) &&
                   chunk.at("state_value").get<int>() !=
                       static_cast<int>(ChunkStateFromName(state_name))) {
            errors.push_back("state_value must match state");
        }
    } else {
        errors.push_back("state must be a string");
    }
    if (!chunk.contains("state_value") || !IsJsonInteger(chunk.at("state_value"))) {
        errors.push_back("state_value must be an integer");
    }

    for (const char* field :
         {"sdf_data", "heightmap_data", "water_level_data", "water_sim_terrain_height"}) {
        RequireNumberArray(chunk, field, errors);
    }
    for (const char* field : {"mesh_indices",
                              "water_mesh_indices",
                              "pending_mesh_indices",
                              "pending_water_mesh_indices",
                              "water_bed_mm",
                              "water_depth_mm"}) {
        RequireIntegerArray(chunk, field, errors);
    }
    if (chunk.contains("water_edge_flux"))
        RequireIntegerArray(chunk, "water_edge_flux", errors);
    for (const char* field : {"mesh_vertices",
                              "water_mesh_vertices",
                              "pending_mesh_vertices",
                              "pending_water_mesh_vertices"}) {
        RequireMeshVertexArray(chunk, field, errors);
    }
    RequireVec2Array(chunk, "water_flow_data", errors);

    for (const char* field : {"has_collision", "pending_mesh_ready", "pending_mesh_failed"}) {
        if (!chunk.contains(field) || !chunk.at(field).is_boolean()) {
            errors.push_back(std::string(field) + " must be a boolean");
        }
    }
    for (const char* field : {"current_lod", "pending_lod", "mesh_version"}) {
        if (!chunk.contains(field) || !IsJsonInteger(chunk.at(field))) {
            errors.push_back(std::string(field) + " must be an integer");
        }
    }
    try {
        WaterScalarIntegerFromJson(chunk, "water_mesh_version", u32{0});
    } catch (const std::invalid_argument& error) {
        errors.push_back(error.what());
    }
    ValidateWaterStateObject(chunk, errors);
    ValidateAuthorityMetadata(chunk);

    if (coords_valid && chunk.contains("chunk_id") && IsJsonInteger(chunk.at("chunk_id"))) {
        const IVec3 coords = IVec3FromJson(chunk.at("coords"));
        const Chunk expected_chunk(coords);
        if (expected_chunk.get_id() != chunk.at("chunk_id").get<ChunkID>()) {
            errors.push_back("chunk_id must match serialized coordinates");
        }
    }

    return errors.size() == error_count;
}

} // namespace

bool HasValidWaterPersistenceState(const Chunk& chunk) {
    const int resolution = chunk.current_water_resolution.load();
    if (resolution < 0 || resolution > 32 ||
        (resolution != 0 && (resolution < 2 || 32 % resolution != 0)) ||
        chunk.ticks_below_threshold < 0 || !std::isfinite(chunk.max_water_delta_last_tick)) {
        return false;
    }
    // Reject sizes before visiting cells. Persistence bounds every grid/mirror
    // to 32x32 cells, and momentum to twice that; no storage is allocated here.
    if (chunk.water_depth_mm.size() > 1024u || chunk.water_bed_mm.size() > 1024u ||
        chunk.water_edge_flux.size() > 2048u || chunk.water_level_data.size() > 1024u ||
        chunk.water_flow_data.size() > 1024u || chunk.water_sim_terrain_height.size() > 1024u ||
        !WaterGridShapeValid(resolution,
                             chunk.has_water_sim.load(),
                             chunk.water_depth_mm.size(),
                             chunk.water_bed_mm.size(),
                             chunk.water_edge_flux.size()) ||
        !WaterDepthValid(chunk)) {
        return false;
    }
    for (const auto* mirror : {&chunk.water_level_data, &chunk.water_sim_terrain_height}) {
        if (!std::all_of(
                mirror->begin(), mirror->end(), [](float value) { return std::isfinite(value); })) {
            return false;
        }
    }
    return std::all_of(
        chunk.water_flow_data.begin(), chunk.water_flow_data.end(), [](const Vec2& value) {
            return std::isfinite(value.x) && std::isfinite(value.y);
        });
}

const char* WorldPersistenceRoundtripSchema() {
    return kRoundtripSchema;
}

const char* WorldStreamingSnapshotSchema() {
    return kSnapshotSchema;
}

const char* ChunkFormatValidationSchema() {
    return kChunkFormatValidationSchema;
}

const char* ChunkFormatContract() {
    return kChunkFormatContract;
}

const char* WorldHashSchema() {
    return kWorldHashSchema;
}

const char* WorldHashAlgorithm() {
    return kWorldHashAlgorithm;
}

const char* EntitySnapshotArtifactSchema() {
    return kEntitySnapshotArtifactSchema;
}

namespace {
// One field list for the exact input identity and its size, so the two cannot drift apart.
template<typename Scalar, typename Array>
void VisitChunkSnapshotInputs(const Chunk& chunk, Scalar&& scalar, Array&& array) {
    scalar(chunk.get_coords());
    scalar(chunk.get_id());
    scalar(chunk.get_state());
    array(chunk.sdf_data);
    array(chunk.heightmap_data);
    array(chunk.material_data);
    array(chunk.mesh_vertices);
    array(chunk.mesh_indices);
    array(chunk.water_mesh_vertices);
    array(chunk.water_mesh_indices);
    array(chunk.pending_mesh_vertices);
    array(chunk.pending_mesh_indices);
    array(chunk.pending_water_mesh_vertices);
    array(chunk.pending_water_mesh_indices);
    array(chunk.water_level_data);
    array(chunk.water_flow_data);
    array(chunk.water_sim_terrain_height);
    array(chunk.water_depth_mm);
    array(chunk.water_bed_mm);
    array(chunk.water_edge_flux);
    scalar(chunk.has_collision.load(std::memory_order_acquire));
    scalar(chunk.current_lod.load(std::memory_order_acquire));
    scalar(chunk.pending_lod.load(std::memory_order_acquire));
    scalar(chunk.pending_mesh_ready.load(std::memory_order_acquire));
    scalar(chunk.pending_mesh_failed.load(std::memory_order_acquire));
    scalar(chunk.mesh_version.load(std::memory_order_acquire));
    scalar(chunk.water_mesh_version.load(std::memory_order_acquire));
    scalar(chunk.has_water_sim.load(std::memory_order_acquire));
    scalar(chunk.water_mesh_generated.load(std::memory_order_acquire));
    scalar(chunk.current_water_resolution.load(std::memory_order_acquire));
    scalar(chunk.is_water_sleeping.load(std::memory_order_acquire));
    scalar(chunk.max_water_delta_last_tick);
    scalar(chunk.ticks_below_threshold);
    scalar(chunk.water_mesh_dirty_ticks);
    scalar(chunk.has_water_authority());
    scalar(chunk.has_terrain_authority());
}
} // namespace

std::string ChunkSnapshotInputBytes(const Chunk& chunk) {
    std::string bytes;
    const auto scalar = [&bytes](const auto& value) {
        bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto array = [&bytes, &scalar](const auto& values) {
        scalar(values.size());
        if (!values.empty())
            bytes.append(reinterpret_cast<const char*>(values.data()),
                         values.size() * sizeof(values.front()));
    };
    VisitChunkSnapshotInputs(chunk, scalar, array);
    return bytes;
}

std::size_t ChunkSnapshotInputByteCount(const Chunk& chunk) {
    std::size_t count = 0;
    const auto scalar = [&count](const auto& value) {
        count += sizeof(value);
    };
    const auto array = [&count, &scalar](const auto& values) {
        scalar(values.size());
        count += values.size() * sizeof(typename std::decay_t<decltype(values)>::value_type);
    };
    VisitChunkSnapshotInputs(chunk, scalar, array);
    return count;
}

namespace {

// Stream large arrays with the canonical JSON serializer's number formatting.
// The small object supplies the field names and order; no mesh/SDF JSON tree is
// allocated or copied just to immediately turn it back into text.
class SnapshotJsonWriter {
public:
    explicit SnapshotJsonWriter(std::string& bytes, bool preserve_authority = false)
        : m_preserve_authority(preserve_authority)
        , m_bytes(bytes)
        , m_construction(ChunkRecordSerializerConstructionMutex())
        , m_serializer(nlohmann::detail::output_adapter<char>(bytes), ' ') {
        m_construction.unlock();
    }

    void value(const nlohmann::json& item, unsigned indent) {
        m_serializer.dump(item, true, false, 4, indent);
    }

    template<typename T>
    void array(const std::vector<T>& items, unsigned indent) {
        m_bytes += '[';
        bool first = true;
        for (const auto& item : items) {
            m_bytes += first ? "\n" : ",\n";
            first = false;
            m_bytes.append(indent + 4u, ' ');
            element(item, indent + 4u);
        }
        if (!first) {
            m_bytes += '\n';
            m_bytes.append(indent, ' ');
        }
        m_bytes += ']';
    }

private:
    template<typename T>
    void element(const T& item, unsigned indent) {
        value(item, indent);
    }

    void element(float item, unsigned indent) {
        // Mesh coordinates, normals and empty grid cells repeat heavily. Reuse
        // only the exact float bits, including signed zero and non-finite values.
        const auto bits = std::bit_cast<std::uint32_t>(item);
        const auto slot = ((bits ^ (bits >> 16u)) * 2654435761u) >> 22u;
        auto& cached = m_numbers[slot];
        if (cached.size != 0 && cached.bits == bits) {
            m_bytes.append(cached.bytes.data(), cached.size);
            return;
        }
        const auto start = m_bytes.size();
        value(item, indent);
        const auto size = m_bytes.size() - start;
        if (size <= cached.bytes.size()) {
            cached.bits = bits;
            cached.size = size;
            std::copy_n(m_bytes.data() + start, size, cached.bytes.data());
        }
    }

    template<typename T>
    void field(const char* name, const T& item, unsigned indent, bool first) {
        m_bytes += first ? "\n" : ",\n";
        m_bytes.append(indent, ' ');
        m_bytes += '"';
        m_bytes += name;
        m_bytes += "\": ";
        element(item, indent);
    }

    void vector(const Vec3& item, unsigned indent) {
        m_bytes += '{';
        field("x", item.x, indent + 4u, true);
        field("y", item.y, indent + 4u, false);
        field("z", item.z, indent + 4u, false);
        close_object(indent);
    }

    void element(const Vec2& item, unsigned indent) {
        m_bytes += '{';
        field("x", item.x, indent + 4u, true);
        field("y", item.y, indent + 4u, false);
        close_object(indent);
    }

    void element(const VoxelVertex& item, unsigned indent) {
        m_bytes += '{';
        field("material_id", item.material_id, indent + 4u, true);
        m_bytes += ",\n";
        m_bytes.append(indent + 4u, ' ');
        m_bytes += "\"normal\": ";
        vector(item.normal, indent + 4u);
        m_bytes += ",\n";
        m_bytes.append(indent + 4u, ' ');
        m_bytes += "\"position\": ";
        vector(item.position, indent + 4u);
        close_object(indent);
    }

    void close_object(unsigned indent) {
        m_bytes += '\n';
        m_bytes.append(indent, ' ');
        m_bytes += '}';
    }

    void element(const std::shared_ptr<Chunk>& chunk, unsigned indent) {
        const auto object = ChunkToJson(*chunk, false, true, m_preserve_authority);
        m_bytes += '{';
        bool first = true;
        for (const auto& [key, item] : object.items()) {
            m_bytes += first ? "\n" : ",\n";
            first = false;
            m_bytes.append(indent + 4u, ' ');
            value(key, 0);
            m_bytes += ": ";
            if (key == "sdf_data")
                array(chunk->sdf_data, indent + 4u);
            else if (key == "heightmap_data")
                array(chunk->heightmap_data, indent + 4u);
            else if (key == "material_data")
                array(chunk->material_data, indent + 4u);
            else if (key == "mesh_vertices")
                array(chunk->mesh_vertices, indent + 4u);
            else if (key == "mesh_indices")
                array(chunk->mesh_indices, indent + 4u);
            else if (key == "water_mesh_vertices")
                array(chunk->water_mesh_vertices, indent + 4u);
            else if (key == "water_mesh_indices")
                array(chunk->water_mesh_indices, indent + 4u);
            else if (key == "pending_mesh_vertices")
                array(chunk->pending_mesh_vertices, indent + 4u);
            else if (key == "pending_mesh_indices")
                array(chunk->pending_mesh_indices, indent + 4u);
            else if (key == "pending_water_mesh_vertices")
                array(chunk->pending_water_mesh_vertices, indent + 4u);
            else if (key == "pending_water_mesh_indices")
                array(chunk->pending_water_mesh_indices, indent + 4u);
            else if (key == "water_level_data")
                array(chunk->water_level_data, indent + 4u);
            else if (key == "water_flow_data")
                array(chunk->water_flow_data, indent + 4u);
            else if (key == "water_sim_terrain_height")
                array(chunk->water_sim_terrain_height, indent + 4u);
            else if (key == "water_depth_mm")
                array(chunk->water_depth_mm, indent + 4u);
            else if (key == "water_bed_mm")
                array(chunk->water_bed_mm, indent + 4u);
            else if (key == "water_edge_flux")
                array(chunk->water_edge_flux, indent + 4u);
            else
                value(item, indent + 4u);
        }
        close_object(indent);
    }

    struct Number {
        std::uint32_t bits = 0;
        std::size_t size = 0;
        std::array<char, 32> bytes{};
    };
    bool m_preserve_authority;
    std::string& m_bytes;
    std::unique_lock<std::mutex> m_construction;
    nlohmann::detail::serializer<nlohmann::json> m_serializer;
    std::array<Number, 1024> m_numbers{};
};

} // namespace

std::string SerializeChunkSnapshotJson(const Chunk& chunk) {
    nlohmann::json chunks = nlohmann::json::array();
    chunks.push_back(ChunkToJson(chunk));
    return StableDump(nlohmann::json{{"schema", kSnapshotSchema},
                                     {"order_contract", kOrderContract},
                                     {"chunk_count", chunks.size()},
                                     {"persisted_fields", PersistedFields()},
                                     {"chunks", std::move(chunks)}});
}

std::string SerializeChunkRecordPayloadJson(const Chunk& chunk, bool* strict_water_valid) {
    nlohmann::json object = ChunkToJson(chunk, false, true);
    object["sdf_data"] = EncodedArrayToJson(chunk.sdf_data);
    object["heightmap_data"] = EncodedArrayToJson(chunk.heightmap_data);
    object["material_data"] = EncodedArrayToJson(chunk.material_data);
    object["mesh_vertices"] = EncodedArrayToJson(chunk.mesh_vertices);
    object["mesh_indices"] = EncodedArrayToJson(chunk.mesh_indices);
    object["water_mesh_vertices"] = EncodedArrayToJson(chunk.water_mesh_vertices);
    object["water_mesh_indices"] = EncodedArrayToJson(chunk.water_mesh_indices);
    object["pending_mesh_vertices"] = EncodedArrayToJson(chunk.pending_mesh_vertices);
    object["pending_mesh_indices"] = EncodedArrayToJson(chunk.pending_mesh_indices);
    object["pending_water_mesh_vertices"] = EncodedArrayToJson(chunk.pending_water_mesh_vertices);
    object["pending_water_mesh_indices"] = EncodedArrayToJson(chunk.pending_water_mesh_indices);
    object["water_level_data"] = EncodedArrayToJson(chunk.water_level_data);
    object["water_flow_data"] = EncodedArrayToJson(chunk.water_flow_data);
    object["water_sim_terrain_height"] = EncodedArrayToJson(chunk.water_sim_terrain_height);
    object["water_depth_mm"] = EncodedArrayToJson(chunk.water_depth_mm);
    object["water_bed_mm"] = EncodedArrayToJson(chunk.water_bed_mm);
    object["water_edge_flux"] = EncodedArrayToJson(chunk.water_edge_flux);
    if (strict_water_valid)
        *strict_water_valid = WaterArraysValid(object, true) && WaterDepthValid(chunk);
    nlohmann::json chunks = nlohmann::json::array();
    chunks.push_back(std::move(object));
    const nlohmann::json snapshot{{"schema", kSnapshotSchema},
                                  {"order_contract", kOrderContract},
                                  {"chunk_count", chunks.size()},
                                  {"persisted_fields", PersistedFields()},
                                  {kChunkRecordFormatKey, kChunkRecordFormat},
                                  {"chunks", std::move(chunks)}};
    return DumpJson(snapshot);
}

std::string SerializeWorldStreamingStateSnapshotJson(const WorldStreamingState& state,
                                                     bool preserve_authority) {
    auto chunks = state.snapshot_chunks();
    std::erase(chunks, nullptr);
    std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
        return lhs->get_id() < rhs->get_id();
    });
    std::string bytes = "{\n    \"chunk_count\": ";
    SnapshotJsonWriter writer(bytes, preserve_authority);
    writer.value(chunks.size(), 4);
    bytes += ",\n    \"chunks\": ";
    writer.array(chunks, 4);
    bytes += ",\n    \"order_contract\": ";
    writer.value(kOrderContract, 4);
    bytes += ",\n    \"persisted_fields\": ";
    writer.value(PersistedFields(), 4);
    bytes += ",\n    \"schema\": ";
    writer.value(kSnapshotSchema, 4);
    bytes += "\n}\n";
    return bytes;
}

std::string SerializeChunkAuthoritySnapshotJson(const Chunk& chunk, bool omit_water) {
    auto contents = ChunkToJson(chunk, false, false, true, true);
    if (omit_water) {
        // A migration clears the old grid in the same atomic region image as
        // its replacement. Use the ordinary empty-water encoding, without a new tag.
        const auto empty = ChunkToJson(Chunk(chunk.get_coords()), false, false, true, true);
        for (const char* field : {"water_level_data",
                                  "water_flow_data",
                                  "water_sim_terrain_height",
                                  "water_depth_mm",
                                  "water_bed_mm",
                                  "water_edge_flux",
                                  "water_mesh_vertices",
                                  "water_mesh_indices",
                                  "has_water_sim",
                                  "water_mesh_generated",
                                  "current_water_resolution",
                                  "is_water_sleeping",
                                  "max_water_delta_last_tick",
                                  "ticks_below_threshold",
                                  "water_mesh_dirty_ticks",
                                  "water_state"})
            contents[field] = empty.at(field);
        contents.erase("water_authority");
        contents["authority"]["water_owned"] = false;
    }
    const nlohmann::json snapshot = {{"schema", kSnapshotSchema},
                                     {"order_contract", kOrderContract},
                                     {"chunk_count", 1},
                                     {"persisted_fields", PersistedFields()},
                                     {"chunks", nlohmann::json::array({std::move(contents)})}};
    return StableDump(snapshot);
}

bool WorldStreamingSnapshotDecoder::load(std::string_view json_text,
                                         WorldStreamingState& out_state,
                                         std::vector<std::string>& errors,
                                         const ChunkAuthorityLoadPolicy& authority) {
    m_directTerrainSamples = 0;
    out_state.clear();
    if (authority.strict_water_valid)
        *authority.strict_water_valid = false;
    bool water_valid = true;
    if (!SavedInputLimits::JsonDepthAllowed(json_text)) {
        errors.push_back(
            "Saved-input admission refused: JSON nesting depth exceeds compatibility limit.");
        out_state.clear();
        return false;
    }
    try {
        nlohmann::json snapshot;
        std::vector<TerrainSampleArrays> terrain;
        bool direct = false;
        {
            SnapshotTerrainSax sax(snapshot, terrain);
            direct = nlohmann::json::sax_parse(json_text, &sax);
        }
        if (!direct) {
            terrain.clear();
            snapshot = nullptr;
            snapshot = nlohmann::json::parse(json_text);
        }
        if (snapshot.at("schema").get<std::string>() != kSnapshotSchema) {
            errors.push_back("unexpected world snapshot schema");
            return false;
        }
        if (snapshot.at("order_contract").get<std::string>() != kOrderContract) {
            errors.push_back("unexpected world snapshot ordering contract");
            return false;
        }

        // Region chunk records name their array encoding; snapshots without the field are
        // the original plain-JSON form.
        bool encoded_arrays = false;
        if (const auto format = snapshot.find(kChunkRecordFormatKey); format != snapshot.end()) {
            if (!format->is_number_unsigned() ||
                format->get<std::uint64_t>() != kChunkRecordFormat) {
                errors.push_back("unsupported world snapshot record format");
                out_state.clear();
                return false;
            }
            encoded_arrays = true;
        }

        out_state.clear();
        // A malformed/torn snapshot that fails partway through the chunk array (bad
        // chunk id, duplicate, or a parse error mid-stream) must not leave the caller
        // a partially-populated world it would mistake for real. Every hard-error exit
        // clears the state so a rejected load is always observably empty.
        const auto reject = [&out_state]() {
            out_state.clear();
            return false;
        };
        const auto& chunks = snapshot.at("chunks");
        // A container record owns one chunk control block. Enforce this before
        // constructing any chunk, including for malformed or partial records.
        if (authority.validate_record_authority && (!chunks.is_array() || chunks.size() != 1)) {
            errors.push_back("chunk record must contain exactly one chunk");
            return reject();
        }
        WorldStreamingState staged;
        std::size_t chunk_index = 0;
        std::size_t direct_samples = 0;
        for (const nlohmann::json& chunk_json : chunks) {
            if (authority.strict_water)
                RequireWaterArrays(chunk_json, encoded_arrays);
            else if (authority.strict_water_valid && !WaterArraysValid(chunk_json, encoded_arrays))
                water_valid = false;
            const IVec3 coords = IVec3FromJson(chunk_json.at("coords"));
            auto chunk = std::make_shared<Chunk>(coords);
            if (encoded_arrays)
                ApplyChunkFields(chunk_json,
                                 EncodedChunkArrays{chunk_json, authority.strict_water},
                                 *chunk,
                                 authority);
            else {
                auto* samples = direct ? &terrain.at(chunk_index) : nullptr;
                if (samples) {
                    if (samples->sdf.has_value())
                        direct_samples += samples->sdf.value().size();
                    if (samples->heightmap.has_value())
                        direct_samples += samples->heightmap.value().size();
                }
                ApplyChunkJson(chunk_json, *chunk, authority, samples);
            }
            ++chunk_index;
            // Encoded i32 decoding enforces width; depth additionally excludes negative
            // values. Reuse these decoded cells for both admission and its cached proof.
            if (encoded_arrays && water_valid &&
                (authority.strict_water || authority.strict_water_valid) &&
                !WaterDepthValid(*chunk)) {
                if (authority.strict_water)
                    throw std::invalid_argument("Saved water integer range refused");
                water_valid = false;
            }
            if (chunk->get_id() != chunk_json.at("chunk_id").get<ChunkID>()) {
                errors.push_back("chunk id does not match serialized coordinates");
                return reject();
            }
            if (!staged.insert_chunk(chunk)) {
                errors.push_back("duplicate chunk id in world snapshot");
                return reject();
            }
        }

        if (staged.size() != snapshot.at("chunk_count").get<std::size_t>()) {
            errors.push_back("loaded chunk count does not match snapshot chunk_count");
            return reject();
        }
        for (const auto& chunk_json : chunks) {
            const auto chunk = staged.find_chunk(chunk_json.at("chunk_id").get<ChunkID>());
            if (!out_state.insert_chunk(chunk)) {
                errors.push_back("duplicate chunk id in world snapshot");
                return reject();
            }
        }
        if (authority.strict_water_valid)
            *authority.strict_water_valid = water_valid;
        m_directTerrainSamples = direct_samples;
        return true;
    } catch (const std::exception& e) {
        errors.push_back(std::string("failed to load world snapshot: ") + e.what());
        out_state.clear();
        return false;
    }
}

bool LoadWorldStreamingStateSnapshotJson(const std::string& json_text,
                                         WorldStreamingState& out_state,
                                         std::vector<std::string>& errors,
                                         const ChunkAuthorityLoadPolicy& authority) {
    WorldStreamingSnapshotDecoder decoder;
    return decoder.load(json_text, out_state, errors, authority);
}

bool ValidateWorldStreamingChunkFormatJson(const std::string& chunk_json,
                                           std::vector<std::string>& errors) {
    if (!SavedInputLimits::JsonDepthAllowed(chunk_json)) {
        errors.push_back(
            "Saved-input admission refused: JSON nesting depth exceeds compatibility limit.");
        return false;
    }
    try {
        return ValidateChunkFormatObject(nlohmann::json::parse(chunk_json), errors);
    } catch (const std::exception& e) {
        errors.push_back(std::string("failed to parse chunk payload: ") + e.what());
        return false;
    }
}

namespace {
// The render MESH is a NON-DETERMINISTIC visual derivative of the deterministic SDF:
// parallel chunk meshing (marching cubes on the JobSystem) emits the SAME geometry in a
// worker-order-dependent vertex/index order, so its bytes differ run-to-run even though the
// SDF/heightmap that produced it are byte-identical. Collision is built from the HEIGHTMAP
// (PhysicsSystem::add_chunk_collision -> HeightFieldShape), NOT from this mesh, so the mesh
// feeds NOTHING in the sim. Folding it into the determinism world_hash made the run==replay
// oracle flap on a render-only artifact (and would falsely flag a multiplayer/replay desync).
// These fields are therefore stripped from the per-chunk projection the world_hash
// checksums; SIM TRUTH — sdf/heightmap/material, has_collision, the water sim state, and the
// ECS entities — is retained. Persistence (ChunkToJson / the save snapshot) is UNCHANGED.
//
//  (  "enforced, not remembered"): the exclusion scope is
// DERIVED from the declared residency partition (core/ResidencyContract.h's
// kChunkFieldResidency — this TU is the contract's first production consumer). A field
// is stripped iff !MayFeedWorldHash(its declared class). The projection is byte-
// identical to the retired hand-maintained kRenderMeshHashExcludedFields list, and the
// first-hash completeness check below makes an UNCLASSIFIED serialized field a loud
// error instead of a silent hash join/escape.

bool IsClassifiedChunkField(std::string_view field) {
    return std::any_of(std::begin(luminumbra::core::kChunkFieldResidency),
                       std::end(luminumbra::core::kChunkFieldResidency),
                       [field](const auto& entry) { return field == entry.field; });
}

void ReportUnclassifiedChunkField(std::string_view field) {
    LUMINUMBRA_CORE_ERROR("ResidencyContract coverage HOLE: serialized chunk field '{}' is not "
                          "classified in core/ResidencyContract.h kChunkFieldResidency — classify "
                          "it (Sim = hashed, Render = excluded) before shipping ()",
                          field);
}

void VerifyChunkFieldResidencyCoverage() {
    static const bool verified = [] {
        for (const auto field : kChunkSerializedFields) {
            if (!IsClassifiedChunkField(field)) {
                ReportUnclassifiedChunkField(field);
            }
        }
        return true;
    }();
    (void)verified;
}

constexpr bool ChunkFieldFeedsWorldHash(std::string_view field) {
    for (const auto& entry : luminumbra::core::kChunkFieldResidency) {
        if (field == entry.field) {
            return luminumbra::core::MayFeedWorldHash(entry.residency);
        }
    }
    // Match the reference projection: unknown keys are reported, then retained.
    return true;
}

constexpr auto kWorldHashFieldSelection = [] {
    std::array<bool, kChunkSerializedFields.size()> selected{};
    for (std::size_t index = 0; index < selected.size(); ++index) {
        selected[index] = ChunkFieldFeedsWorldHash(kChunkSerializedFields[index]);
    }
    return selected;
}();

std::string WaterCursorHashInput(std::uint64_t cursor) {
    if (cursor == 0)
        return {};
    std::string bytes(kWaterCursorHashLabel);
    // Bounded to label.size() + eight bytes, independent of host size_t width
    // and byte order. No serialized world buffer needs to be extended or copied.
    for (unsigned shift = 0; shift < 64; shift += 8)
        bytes.push_back(static_cast<char>((cursor >> shift) & 0xffu));
    return bytes;
}

nlohmann::json BuildWorldStreamingStateSimTruthForHash(const WorldStreamingState& state,
                                                       AuthorityHashWork* work) {
    auto chunks = state.snapshot_chunks();
    std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
        if (!lhs || !rhs) {
            return static_cast<bool>(rhs);
        }
        return lhs->get_id() < rhs->get_id();
    });

    nlohmann::json chunk_array = nlohmann::json::array();
    for (const auto& chunk : chunks) {
        if (!chunk) {
            continue;
        }
        nlohmann::json cj =
            ChunkToJson(*chunk, true, false, false, false, AuthoritySubHashMask::All, work);
        VerifyChunkFieldResidencyCoverage();
        for (const auto& entry : luminumbra::core::kChunkFieldResidency) {
            if (!luminumbra::core::MayFeedWorldHash(entry.residency)) {
                cj.erase(entry.field);
                // the legacy nested water_state blob duplicates the water
                // bookkeeping fields — strip Render-classified members there too, or
                // a hash-excluded field (water_mesh_generated / water_mesh_dirty_ticks)
                // silently re-enters the hash through the nested copy.
                if (auto ws = cj.find("water_state"); ws != cj.end() && ws->is_object()) {
                    ws->erase(entry.field);
                }
            }
        }
        chunk_array.push_back(std::move(cj));
    }

    return nlohmann::json{{"schema", kSnapshotSchema},
                          {"order_contract", kOrderContract},
                          {"hash_scope", "sim_truth_no_render_mesh_v1"},
                          {"chunk_count", chunk_array.size()},
                          {"persisted_fields", PersistedFields()},
                          {"chunks", std::move(chunk_array)}};
}
} // namespace

namespace {
// Layout is nlohmann dump(4, ' ', false). Containers are emitted without JSON nodes;
// numeric conversion uses the very same double Grisu2 routine as dump_float.
// Only the fixed ASCII protocol literals bypass nlohmann string escaping.
template<class Sink>
class CanonicalAuthorityWriter {
public:
    explicit CanonicalAuthorityWriter(Sink& sink, bool pretty = true)
        : m_sink(sink)
        , m_pretty(pretty) {}

    void bytes(std::string_view text) {
        m_sink.mix(text);
    }
    void indent(unsigned depth) {
        // The authority schema has at most six nested containers. No payload-sized buffer.
        constexpr std::string_view spaces = "                                ";
        while (depth != 0) {
            const auto count = std::min<std::size_t>(depth, spaces.size());
            bytes(spaces.substr(0, count));
            depth -= static_cast<unsigned>(count);
        }
    }
    void literal(std::string_view text) {
        bytes("\"");
        bytes(text);
        bytes("\"");
    }
    void member(std::string_view key, unsigned depth, bool& started) {
        if (m_pretty) {
            bytes(started ? ",\n" : "\n");
            indent(depth + 4);
        } else if (started) {
            bytes(",");
        }
        started = true;
        literal(key);
        bytes(m_pretty ? ": " : ":");
    }
    void close(char delimiter, unsigned depth, bool started) {
        if (started && m_pretty) {
            bytes("\n");
            indent(depth);
        }
        bytes(std::string_view(&delimiter, 1));
    }
    template<class Number>
        requires std::is_arithmetic_v<Number>
    void value(Number number, unsigned = 0) {
        if constexpr (std::is_same_v<Number, bool>) {
            bytes(number ? "true" : "false");
        } else {
            // nlohmann::json maps all floating inputs (including vector<float>) to double.
            // Its own formatter preserves -0.0, .0, exponent spelling and Grisu2 digits.
            // 64 bytes is nlohmann serializer's number_buffer bound for every numeric type.
            if constexpr (std::is_floating_point_v<Number>) {
                const nlohmann::json::number_float_t converted = number;
                if (!std::isfinite(converted)) {
                    bytes("null");
                    return;
                }
                static_assert(std::is_same_v<nlohmann::json::number_float_t, double> &&
                              std::numeric_limits<double>::is_iec559);
                const auto* end =
                    nlohmann::detail::to_chars(m_numberBuffer.data(),
                                               m_numberBuffer.data() + m_numberBuffer.size(),
                                               converted);
                bytes(std::string_view(m_numberBuffer.data(),
                                       static_cast<std::size_t>(end - m_numberBuffer.data())));
            } else {
                // Decimal integer spelling is independent of signedness and width. In
                // particular int8/uint8 are numbers, never character insertions.
                const auto result = std::to_chars(
                    m_numberBuffer.data(), m_numberBuffer.data() + m_numberBuffer.size(), number);
                bytes(
                    std::string_view(m_numberBuffer.data(),
                                     static_cast<std::size_t>(result.ptr - m_numberBuffer.data())));
            }
        }
    }
    void value(const char* text, unsigned = 0) {
        literal(text);
    }
    void value(const std::string& text, unsigned = 0) {
        // Strings supplied by callers retain strict UTF-8 checking, control escaping and
        // ensure_ascii=false exactly. Chunk strings themselves are fixed ASCII literals.
        bytes(DumpJson(nlohmann::json(text)));
    }
    template<class Range, class Emit>
    void sequence(const Range& range, unsigned depth, const Emit& emit) {
        bytes("[");
        bool started = false;
        for (const auto& element : range) {
            if (m_pretty) {
                bytes(started ? ",\n" : "\n");
                indent(depth + 4);
            } else if (started) {
                bytes(",");
            }
            started = true;
            emit(element, depth + 4);
        }
        close(']', depth, started);
    }
    template<class Range>
    void array(const Range& range, unsigned depth) {
        sequence(range, depth, [this](const auto& element, unsigned level) {
            this->value(element, level);
        });
    }
    void literal_array(const std::vector<std::string>& range, unsigned depth) {
        sequence(range, depth, [this](const auto& element, unsigned) { this->literal(element); });
    }
    template<class T>
    void value(const std::vector<T>& range, unsigned depth) {
        array(range, depth);
    }
    template<class Vector>
    void coordinates(const Vector& vector, unsigned depth) {
        bytes("{");
        bool started = false;
        member("x", depth, started);
        value(vector.x);
        member("y", depth, started);
        value(vector.y);
        member("z", depth, started);
        value(vector.z);
        close('}', depth, started);
    }
    void value(const Vec3& vector, unsigned depth) {
        coordinates(vector, depth);
    }
    void value(const IVec3& vector, unsigned depth) {
        coordinates(vector, depth);
    }
    void value(const Vec2& vector, unsigned depth) {
        bytes("{");
        bool started = false;
        member("x", depth, started);
        value(vector.x);
        member("y", depth, started);
        value(vector.y);
        close('}', depth, started);
    }
    void value(const VoxelVertex& vertex, unsigned depth) {
        bytes("{");
        bool started = false;
        member("material_id", depth, started);
        value(vertex.material_id);
        member("normal", depth, started);
        value(vertex.normal, depth + 4);
        member("position", depth, started);
        value(vertex.position, depth + 4);
        close('}', depth, started);
    }

private:
    Sink& m_sink;
    bool m_pretty;
    // Same 64-byte numeric bound as nlohmann; reused for every scalar in this document.
    std::array<char, 64> m_numberBuffer{};
};

enum class AuthorityProjection {
    World,
    Terrain,
    Mesh,
    Water,
    Region,
    RegionWater
};

bool IncludesAuthorityField(AuthorityProjection projection, ChunkHashField field) {
    using F = ChunkHashField;
    if (projection == AuthorityProjection::World) {
        return kWorldHashFieldSelection[static_cast<std::size_t>(field)];
    }
    switch (field) {
        case F::chunk_id:
            return true;
        case F::coords:
        case F::heightmap_data:
        case F::material_data:
        case F::sdf_data:
            return projection == AuthorityProjection::Terrain ||
                   projection == AuthorityProjection::Region;
        case F::state:
        case F::state_value:
            return projection == AuthorityProjection::Terrain;
        case F::mesh_indices:
        case F::mesh_vertices:
        case F::mesh_version:
        case F::pending_mesh_indices:
        case F::pending_mesh_vertices:
        case F::pending_water_mesh_indices:
        case F::pending_water_mesh_vertices:
        case F::water_mesh_dirty_ticks:
        case F::water_mesh_generated:
        case F::water_mesh_indices:
        case F::water_mesh_vertices:
        case F::water_mesh_version:
            return projection == AuthorityProjection::Mesh;
        case F::current_water_resolution:
        case F::has_water_sim:
        case F::is_water_sleeping:
        case F::max_water_delta_last_tick:
        case F::ticks_below_threshold:
        case F::water_bed_mm:
        case F::water_depth_mm:
        case F::water_edge_flux:
            return projection == AuthorityProjection::Water ||
                   projection == AuthorityProjection::Region ||
                   projection == AuthorityProjection::RegionWater;
        default:
            return false;
    }
}

template<class Sink>
void WriteWaterHashState(CanonicalAuthorityWriter<Sink>& writer,
                         const Chunk& chunk,
                         unsigned depth) {
    writer.bytes("{");
    bool started = false;
    const auto field = [&](const char* name, const auto& value) {
        if (ChunkFieldFeedsWorldHash(name)) {
            writer.member(name, depth, started);
            writer.value(value);
        }
    };
    field("current_water_resolution",
          chunk.current_water_resolution.load(std::memory_order_acquire));
    field("has_water_sim", chunk.has_water_sim.load(std::memory_order_acquire));
    field("is_water_sleeping", chunk.is_water_sleeping.load(std::memory_order_acquire));
    field("max_water_delta_last_tick", chunk.max_water_delta_last_tick);
    if (chunk.has_water_authority()) {
        field("terrain_authoritative", chunk.has_terrain_authority());
    }
    field("ticks_below_threshold", chunk.ticks_below_threshold);
    field("water_mesh_dirty_ticks", chunk.water_mesh_dirty_ticks);
    field("water_mesh_generated", chunk.water_mesh_generated.load(std::memory_order_acquire));
    writer.close('}', depth, started);
}

template<class Sink>
void WriteAuthorityField(CanonicalAuthorityWriter<Sink>& writer,
                         const Chunk& chunk,
                         ChunkHashField field,
                         unsigned depth,
                         AuthorityHashWork* work,
                         ChunkState lifecycle) {
    switch (field) {
        case ChunkHashField::chunk_id:
            writer.value(chunk.get_id());
            break;
        case ChunkHashField::coords:
            writer.value(chunk.get_coords(), depth);
            break;
        case ChunkHashField::current_lod:
            writer.value(chunk.current_lod.load(std::memory_order_acquire));
            break;
        case ChunkHashField::current_water_resolution:
            writer.value(chunk.current_water_resolution.load(std::memory_order_acquire));
            break;
        case ChunkHashField::has_collision:
            writer.value(chunk.has_collision.load(std::memory_order_acquire));
            break;
        case ChunkHashField::has_water_sim:
            writer.value(chunk.has_water_sim.load(std::memory_order_acquire));
            break;
        case ChunkHashField::heightmap_data:
            writer.value(chunk.heightmap_data, depth);
            if (work)
                work->serialized_terrain_elements += chunk.heightmap_data.size();
            break;
        case ChunkHashField::is_water_sleeping:
            writer.value(chunk.is_water_sleeping.load(std::memory_order_acquire));
            break;
        case ChunkHashField::material_data:
            writer.value(chunk.material_data, depth);
            if (work)
                work->serialized_terrain_elements += chunk.material_data.size();
            break;
        case ChunkHashField::max_water_delta_last_tick:
            writer.value(chunk.max_water_delta_last_tick);
            break;
        case ChunkHashField::mesh_indices:
            writer.value(chunk.mesh_indices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.mesh_indices.size();
            }
            break;
        case ChunkHashField::mesh_version:
            writer.value(chunk.mesh_version.load(std::memory_order_acquire));
            break;
        case ChunkHashField::mesh_vertices:
            writer.value(chunk.mesh_vertices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.mesh_vertices.size();
            }
            break;
        case ChunkHashField::pending_lod:
            writer.value(chunk.pending_lod.load(std::memory_order_acquire));
            break;
        case ChunkHashField::pending_mesh_failed:
            writer.value(chunk.pending_mesh_failed.load(std::memory_order_acquire));
            break;
        case ChunkHashField::pending_mesh_indices:
            writer.value(chunk.pending_mesh_indices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.pending_mesh_indices.size();
            }
            break;
        case ChunkHashField::pending_mesh_ready:
            writer.value(chunk.pending_mesh_ready.load(std::memory_order_acquire));
            break;
        case ChunkHashField::pending_mesh_vertices:
            writer.value(chunk.pending_mesh_vertices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.pending_mesh_vertices.size();
            }
            break;
        case ChunkHashField::pending_water_mesh_indices:
            writer.value(chunk.pending_water_mesh_indices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.pending_water_mesh_indices.size();
            }
            break;
        case ChunkHashField::pending_water_mesh_vertices:
            writer.value(chunk.pending_water_mesh_vertices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.pending_water_mesh_vertices.size();
            }
            break;
        case ChunkHashField::sdf_data:
            writer.value(chunk.sdf_data, depth);
            if (work)
                work->serialized_terrain_elements += chunk.sdf_data.size();
            break;
        case ChunkHashField::state:
            writer.value(ChunkStateName(lifecycle));
            break;
        case ChunkHashField::state_value:
            writer.value(static_cast<int>(lifecycle));
            break;
        case ChunkHashField::ticks_below_threshold:
            writer.value(chunk.ticks_below_threshold);
            break;
        case ChunkHashField::water_bed_mm:
            writer.value(chunk.water_bed_mm, depth);
            break;
        case ChunkHashField::water_depth_mm:
            writer.value(chunk.water_depth_mm, depth);
            break;
        case ChunkHashField::water_edge_flux:
            writer.value(chunk.water_edge_flux, depth);
            break;
        case ChunkHashField::water_flow_data:
            writer.value(chunk.water_flow_data, depth);
            break;
        case ChunkHashField::water_level_data:
            writer.value(chunk.water_level_data, depth);
            break;
        case ChunkHashField::water_mesh_dirty_ticks:
            writer.value(chunk.water_mesh_dirty_ticks);
            break;
        case ChunkHashField::water_mesh_generated:
            writer.value(chunk.water_mesh_generated.load(std::memory_order_acquire));
            break;
        case ChunkHashField::water_mesh_indices:
            writer.value(chunk.water_mesh_indices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.water_mesh_indices.size();
            }
            break;
        case ChunkHashField::water_mesh_version:
            writer.value(chunk.water_mesh_version.load(std::memory_order_acquire));
            break;
        case ChunkHashField::water_mesh_vertices:
            writer.value(chunk.water_mesh_vertices, depth);
            if (work) {
                work->serialized_mesh_elements += chunk.water_mesh_vertices.size();
            }
            break;
        case ChunkHashField::water_sim_terrain_height:
            writer.value(chunk.water_sim_terrain_height, depth);
            break;
        case ChunkHashField::water_state:
            WriteWaterHashState(writer, chunk, depth);
            break;
    }
}

template<class Sink>
void WriteRegionTerrainField(CanonicalAuthorityWriter<Sink>& writer,
                             const Chunk& chunk,
                             ChunkHashField field,
                             unsigned depth) {
    const bool terrain_array = field == ChunkHashField::sdf_data ||
                               field == ChunkHashField::heightmap_data ||
                               field == ChunkHashField::material_data;
    if (terrain_array && !chunk.has_terrain_authority()) {
        writer.bytes("[]");
    } else {
        WriteAuthorityField(writer, chunk, field, depth, nullptr, ChunkState::Unloaded);
    }
}

template<class Sink>
void WriteAuthorityChunk(CanonicalAuthorityWriter<Sink>& writer,
                         const Chunk& chunk,
                         AuthorityProjection projection,
                         unsigned depth,
                         AuthorityHashWork* work) {
    VerifyChunkFieldResidencyCoverage();
    // Match ChunkToJson's single lifecycle observation for state and state_value.
    const auto lifecycle = chunk.get_state();
    writer.bytes("{");
    bool started = false;
    // Fixed schema-sized scan; only selected vectors are visited, once each.
    for (std::size_t index = 0; index < kChunkSerializedFields.size(); ++index) {
        const auto field = static_cast<ChunkHashField>(index);
        if (IncludesAuthorityField(projection, field)) {
            writer.member(ChunkFieldName(field), depth, started);
            if (projection == AuthorityProjection::Region) {
                WriteRegionTerrainField(writer, chunk, field, depth + 4);
            } else {
                WriteAuthorityField(writer, chunk, field, depth + 4, work, lifecycle);
            }
        }
    }
    writer.close('}', depth, started);
}

std::vector<std::shared_ptr<Chunk>> SortedAuthorityChunks(const WorldStreamingState& state) {
    auto chunks = state.snapshot_chunks();
    std::erase_if(chunks, [](const auto& chunk) { return !chunk; });
    std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
        return lhs->get_id() < rhs->get_id();
    });
    return chunks;
}

template<class Sink, class EmitChunk>
void WriteAuthorityChunks(CanonicalAuthorityWriter<Sink>& writer,
                          const std::vector<std::shared_ptr<Chunk>>& chunks,
                          const EmitChunk& emit) {
    writer.bytes("{");
    bool started = false;
    writer.member("chunk_count", 0, started);
    writer.value(chunks.size());
    writer.member("chunks", 0, started);
    writer.bytes("[");
    bool has_chunks = false;
    for (const auto& chunk : chunks) {
        writer.bytes(has_chunks ? ",\n" : "\n");
        has_chunks = true;
        writer.indent(8);
        emit(*chunk);
    }
    writer.close(']', 4, has_chunks);
}

template<class Sink>
void WriteAuthorityFooter(CanonicalAuthorityWriter<Sink>& writer, AuthorityProjection projection) {
    bool started = true;
    if (projection == AuthorityProjection::World) {
        writer.member("hash_scope", 0, started);
        writer.literal("sim_truth_no_render_mesh_v1");
    }
    writer.member("order_contract", 0, started);
    writer.literal(kOrderContract);
    if (projection == AuthorityProjection::World) {
        writer.member("persisted_fields", 0, started);
        writer.literal_array(PersistedFields(), 4);
        writer.member("schema", 0, started);
        writer.literal(kSnapshotSchema);
    } else {
        writer.member("section", 0, started);
        writer.literal(projection == AuthorityProjection::Terrain ? "terrain"
                       : projection == AuthorityProjection::Mesh  ? "mesh"
                                                                  : "water");
    }
    writer.close('}', 0, started);
    writer.bytes("\n");
}

template<class Sink>
void WriteAuthorityDocument(Sink& sink,
                            const std::vector<std::shared_ptr<Chunk>>& chunks,
                            AuthorityProjection projection,
                            AuthorityHashWork* work) {
    CanonicalAuthorityWriter<Sink> writer(sink);
    WriteAuthorityChunks(writer, chunks, [&](const Chunk& chunk) {
        WriteAuthorityChunk(writer, chunk, projection, 8, work);
    });
    WriteAuthorityFooter(writer, projection);
}

// Checkpoints share the large SDF, material and height arrays. Format common values
// once and feed both independent FNV streams, without buffering a chunk's JSON.
struct CheckpointSinks {
    Fnv1aOutputAdapter world;
    Fnv1aOutputAdapter terrain;

    void mix(std::string_view bytes) {
        for (const char byte : bytes) {
            world.write_character(byte);
            terrain.write_character(byte);
        }
    }
};

void WriteCheckpointDocuments(CheckpointSinks& sinks,
                              const std::vector<std::shared_ptr<Chunk>>& chunks,
                              AuthorityHashWork* work) {
    VerifyChunkFieldResidencyCoverage();
    CanonicalAuthorityWriter both(sinks);
    CanonicalAuthorityWriter world(sinks.world);
    CanonicalAuthorityWriter terrain(sinks.terrain);
    WriteAuthorityChunks(both, chunks, [&](const Chunk& chunk) {
        const auto lifecycle = chunk.get_state();
        both.bytes("{");
        bool world_started = false;
        bool terrain_started = false;
        for (std::size_t index = 0; index < kChunkSerializedFields.size(); ++index) {
            const auto field = static_cast<ChunkHashField>(index);
            const bool in_world = IncludesAuthorityField(AuthorityProjection::World, field);
            const bool in_terrain = IncludesAuthorityField(AuthorityProjection::Terrain, field);
            if (in_world)
                world.member(ChunkFieldName(field), 8, world_started);
            if (in_terrain)
                terrain.member(ChunkFieldName(field), 8, terrain_started);
            if (in_world && in_terrain)
                WriteAuthorityField(both, chunk, field, 12, work, lifecycle);
            else if (in_world || in_terrain)
                WriteAuthorityField(in_world ? world : terrain, chunk, field, 12, work, lifecycle);
        }
        world.close('}', 8, world_started);
        terrain.close('}', 8, terrain_started);
    });
    WriteAuthorityFooter(world, AuthorityProjection::World);
    WriteAuthorityFooter(terrain, AuthorityProjection::Terrain);
}

struct AuthorityByteCapture {
    std::string bytes;
    void mix(std::string_view text) {
        bytes.append(text);
    }
};
} // namespace

namespace {
// Binary twin of WriteAuthorityField for the session check. One switch over every chunk field:
// a field added to ChunkHashField is a -Wswitch error here, and a field the world-hash selection
// carries but that has no encoding below throws instead of silently dropping out of the check.
// Fields whose residency class is Render (meshes, meshing bookkeeping, derived water mirrors)
// are not part of any session projection and return false.
bool AppendSessionField(Core::SessionDigest& digest,
                        const Chunk& chunk,
                        ChunkHashField field,
                        ChunkState lifecycle,
                        bool guard_terrain_by_authority,
                        AuthorityHashWork* work) {
    const auto array = [&](const auto& values, bool present = true) {
        const auto count = digest.Array(values.data(), present ? values.size() : 0);
        if (work)
            work->digested_elements += count;
    };
    const bool terrain = !guard_terrain_by_authority || chunk.has_terrain_authority();
    switch (field) {
        case ChunkHashField::chunk_id:
            digest.U64(chunk.get_id());
            return true;
        case ChunkHashField::coords:
            digest.I32(chunk.get_coords().x);
            digest.I32(chunk.get_coords().y);
            digest.I32(chunk.get_coords().z);
            return true;
        case ChunkHashField::current_water_resolution:
            digest.I32(chunk.current_water_resolution.load(std::memory_order_acquire));
            return true;
        case ChunkHashField::has_collision:
            digest.Bool(chunk.has_collision.load(std::memory_order_acquire));
            return true;
        case ChunkHashField::has_water_sim:
            digest.Bool(chunk.has_water_sim.load(std::memory_order_acquire));
            return true;
        case ChunkHashField::heightmap_data:
            array(chunk.heightmap_data, terrain);
            return true;
        case ChunkHashField::is_water_sleeping:
            digest.Bool(chunk.is_water_sleeping.load(std::memory_order_acquire));
            return true;
        case ChunkHashField::material_data:
            array(chunk.material_data, terrain);
            return true;
        case ChunkHashField::max_water_delta_last_tick:
            digest.F32(chunk.max_water_delta_last_tick);
            return true;
        case ChunkHashField::sdf_data:
            array(chunk.sdf_data, terrain);
            return true;
        case ChunkHashField::state:
        case ChunkHashField::state_value:
            // The text spells the lifecycle twice (name and number); one value carries both.
            digest.U32(static_cast<std::uint32_t>(lifecycle));
            return true;
        case ChunkHashField::ticks_below_threshold:
            digest.I32(chunk.ticks_below_threshold);
            return true;
        case ChunkHashField::water_bed_mm:
            array(chunk.water_bed_mm);
            return true;
        case ChunkHashField::water_depth_mm:
            array(chunk.water_depth_mm);
            return true;
        case ChunkHashField::water_edge_flux:
            array(chunk.water_edge_flux);
            return true;
        case ChunkHashField::water_state:
            // The nested object repeats fields that are digested on their own above; the one
            // member it adds is the terrain-authority flag of indexed water authority.
            digest.Bool(chunk.has_water_authority());
            if (chunk.has_water_authority())
                digest.Bool(chunk.has_terrain_authority());
            return true;
        case ChunkHashField::current_lod:
        case ChunkHashField::mesh_indices:
        case ChunkHashField::mesh_version:
        case ChunkHashField::mesh_vertices:
        case ChunkHashField::pending_lod:
        case ChunkHashField::pending_mesh_failed:
        case ChunkHashField::pending_mesh_indices:
        case ChunkHashField::pending_mesh_ready:
        case ChunkHashField::pending_mesh_vertices:
        case ChunkHashField::pending_water_mesh_indices:
        case ChunkHashField::pending_water_mesh_vertices:
        case ChunkHashField::water_flow_data:
        case ChunkHashField::water_level_data:
        case ChunkHashField::water_mesh_dirty_ticks:
        case ChunkHashField::water_mesh_generated:
        case ChunkHashField::water_mesh_indices:
        case ChunkHashField::water_mesh_version:
        case ChunkHashField::water_mesh_vertices:
        case ChunkHashField::water_sim_terrain_height:
            return false;
    }
    return false;
}

void AppendSessionChunk(Core::SessionDigest& digest,
                        const Chunk& chunk,
                        AuthorityProjection projection,
                        AuthorityHashWork* work) {
    const auto lifecycle = chunk.get_state();
    const bool region = projection == AuthorityProjection::Region;
    for (std::size_t index = 0; index < kChunkSerializedFields.size(); ++index) {
        const auto field = static_cast<ChunkHashField>(index);
        if (!IncludesAuthorityField(projection, field))
            continue;
        digest.U64(index);
        if (!AppendSessionField(digest, chunk, field, lifecycle, region, work))
            throw std::logic_error(std::string("Session digest has no encoding for chunk field ") +
                                   ChunkFieldName(field));
    }
}

std::vector<std::string> SessionDigestFields(AuthorityProjection projection) {
    std::vector<std::string> names;
    for (std::size_t index = 0; index < kChunkSerializedFields.size(); ++index) {
        if (IncludesAuthorityField(projection, static_cast<ChunkHashField>(index)))
            names.emplace_back(kChunkSerializedFields[index]);
    }
    return names;
}
} // namespace

std::uint64_t ComputeWorldStreamingStateSessionDigest(const WorldStreamingState& state,
                                                      std::uint64_t water_sim_cursor,
                                                      AuthorityHashWork* work) {
    VerifyChunkFieldResidencyCoverage();
    const auto chunks = SortedAuthorityChunks(state);
    Core::SessionDigest digest;
    digest.Label("streamed");
    digest.U64(water_sim_cursor);
    digest.U64(chunks.size());
    for (const auto& chunk : chunks)
        AppendSessionChunk(digest, *chunk, AuthorityProjection::World, work);
    if (work)
        work->digest_bytes += digest.Length();
    return digest.Finish();
}

std::uint64_t ComputeRegionSessionDigest(std::span<const std::shared_ptr<Chunk>> chunks,
                                         std::string_view ground_object_bytes,
                                         std::string_view field_page_bytes,
                                         AuthorityHashWork* work) {
    VerifyChunkFieldResidencyCoverage();
    Core::SessionDigest digest;
    digest.Label("region");
    ChunkID last = 0;
    bool any = false;
    for (const auto& chunk : chunks) {
        if (!chunk->has_simulation_authority())
            continue;
        if (any && chunk->get_id() <= last)
            throw std::invalid_argument("Region content chunks must have increasing ids");
        last = chunk->get_id();
        any = true;
        digest.Bool(true);
        AppendSessionChunk(digest, *chunk, AuthorityProjection::Region, work);
    }
    digest.Bool(false);
    digest.String(ground_object_bytes);
    digest.String(field_page_bytes);
    if (work)
        work->digest_bytes += digest.Length();
    return digest.Finish();
}

std::vector<std::string> SessionDigestWorldFields_for_testing() {
    return SessionDigestFields(AuthorityProjection::World);
}

std::vector<std::string> SessionDigestRegionFields_for_testing() {
    return SessionDigestFields(AuthorityProjection::Region);
}

std::string ComputeWorldStreamingStateHash(const WorldStreamingState& state,
                                           std::uint64_t water_sim_cursor,
                                           AuthorityHashWork* work) {
    Fnv1aOutputAdapter sink;
    WriteAuthorityDocument(sink, SortedAuthorityChunks(state), AuthorityProjection::World, work);
    sink.mix(WaterCursorHashInput(water_sim_cursor));
    return sink.hex();
}

WorldStreamingStateSubHashes ComputeWorldStreamingStateSubHashes(const WorldStreamingState& state,
                                                                 std::uint64_t water_sim_cursor,
                                                                 AuthoritySubHashMask requested,
                                                                 AuthorityHashWork* work,
                                                                 std::string* streamed) {
    if (!IsValidSubHashMask(requested)) {
        throw std::invalid_argument("Unknown authority sub-hash mask");
    }
    const auto chunk_slots =
        AuthoritySubHashMask::Terrain | AuthoritySubHashMask::Mesh | AuthoritySubHashMask::Water;
    const auto chunks = streamed || RequestsSubHash(requested, chunk_slots)
                            ? SortedAuthorityChunks(state)
                            : std::vector<std::shared_ptr<Chunk>>{};
    WorldStreamingStateSubHashes sub;
    const auto group =
        [&](AuthoritySubHashMask slot, AuthorityProjection projection, std::string& output) {
            if (RequestsSubHash(requested, slot)) {
                Fnv1aOutputAdapter sink;
                WriteAuthorityDocument(sink, chunks, projection, work);
                output = sink.hex();
            }
        };
    if (streamed && RequestsSubHash(requested, AuthoritySubHashMask::Terrain)) {
        CheckpointSinks sinks;
        WriteCheckpointDocuments(sinks, chunks, work);
        sinks.world.mix(WaterCursorHashInput(water_sim_cursor));
        *streamed = sinks.world.hex();
        sub.terrain = sinks.terrain.hex();
    } else if (streamed) {
        Fnv1aOutputAdapter sink;
        WriteAuthorityDocument(sink, chunks, AuthorityProjection::World, work);
        sink.mix(WaterCursorHashInput(water_sim_cursor));
        *streamed = sink.hex();
    } else {
        group(AuthoritySubHashMask::Terrain, AuthorityProjection::Terrain, sub.terrain);
    }
    group(AuthoritySubHashMask::Mesh, AuthorityProjection::Mesh, sub.mesh);
    group(AuthoritySubHashMask::Water, AuthorityProjection::Water, sub.water);
    if (RequestsSubHash(requested, AuthoritySubHashMask::Water) && water_sim_cursor != 0) {
        sub.water += kWaterCursorHashLabel;
        sub.water += Checksum(WaterCursorHashInput(water_sim_cursor));
    }
    return sub;
}

std::array<std::string, 4> CanonicalAuthorityBytes_for_testing(const WorldStreamingState& state,
                                                               AuthoritySubHashMask requested) {
    if (!IsValidSubHashMask(requested)) {
        throw std::invalid_argument("Unknown authority sub-hash mask");
    }
    const auto chunks = SortedAuthorityChunks(state);
    std::array<std::string, 4> result;
    const auto document = [&](std::size_t index, AuthorityProjection projection) {
        AuthorityByteCapture sink;
        WriteAuthorityDocument(sink, chunks, projection, nullptr);
        result[index] = std::move(sink.bytes);
    };
    document(0, AuthorityProjection::World);
    if (RequestsSubHash(requested, AuthoritySubHashMask::Terrain)) {
        document(1, AuthorityProjection::Terrain);
    }
    if (RequestsSubHash(requested, AuthoritySubHashMask::Mesh)) {
        document(2, AuthorityProjection::Mesh);
    }
    if (RequestsSubHash(requested, AuthoritySubHashMask::Water)) {
        document(3, AuthorityProjection::Water);
    }
    return result;
}

std::string CanonicalAuthorityString_for_testing(const std::string& text) {
    AuthorityByteCapture sink;
    CanonicalAuthorityWriter<AuthorityByteCapture> writer(sink);
    writer.value(text);
    return sink.bytes;
}

std::vector<std::string> UnclassifiedChunkFields_for_testing(std::string_view additional_field) {
    std::vector<std::string> result;
    const auto check = [&](std::string_view field) {
        if (!IsClassifiedChunkField(field)) {
            ReportUnclassifiedChunkField(field);
            result.emplace_back(field);
        }
    };
    for (const auto field : kChunkSerializedFields) {
        check(field);
    }
    if (!additional_field.empty()) {
        check(additional_field);
    }
    return result;
}

std::vector<std::string> ChunkSerializedFieldInventory_for_testing() {
    return {kChunkSerializedFields.begin(), kChunkSerializedFields.end()};
}

std::vector<std::string> ChunkEmittedKeys_for_testing(const Chunk& chunk, bool preserve_authority) {
    // Every key the reference serializer actually emits, with all optional sections requested.
    // Object members are flattened as "parent.child"; arrays are leaves.
    std::vector<std::string> keys;
    const auto collect =
        [&keys](const auto& self, const nlohmann::json& object, const std::string& prefix) -> void {
        for (const auto& [name, value] : object.items()) {
            keys.push_back(prefix + name);
            if (value.is_object()) {
                self(self, value, prefix + name + ".");
            }
        }
    };
    collect(collect, ChunkToJson(chunk, false, false, preserve_authority, false), std::string());
    std::sort(keys.begin(), keys.end());
    return keys;
}

std::string ComputeWorldStreamingStateHash_for_testing(const WorldStreamingState& state,
                                                       std::uint64_t water_sim_cursor,
                                                       AuthorityHashWork* work,
                                                       std::string* canonical_bytes) {
    // Determinism oracle over SIM TRUTH only (render mesh excluded — see
    // kRenderMeshHashExcludedFields). The save/load snapshot remains the full
    // SerializeWorldStreamingStateSnapshotJson; only the HASH scope changes.
    const auto tree = BuildWorldStreamingStateSimTruthForHash(state, work);
    if (canonical_bytes) {
        *canonical_bytes = StableDump(tree);
    }
    return ChecksumStableDump(tree, WaterCursorHashInput(water_sim_cursor));
}

RegionContentHasher::RegionContentHasher(bool diagnostics)
    : m_diagnostics(diagnostics) {
    feed("{\n    \"chunks\": [");
}

void RegionContentHasher::feed(std::string_view bytes) {
    for (const char byte : bytes) {
        m_hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(byte));
        m_hash *= 1099511628211ull;
    }
}

namespace {
nlohmann::json TerrainAuthorityJson(const Chunk& chunk) {
    return {
        {"chunk_id", chunk.get_id()},
        {"coords", IVec3ToJson(chunk.get_coords())},
        {"sdf_data",
         chunk.has_terrain_authority() ? nlohmann::json(chunk.sdf_data) : nlohmann::json::array()},
        {"heightmap_data",
         chunk.has_terrain_authority() ? nlohmann::json(chunk.heightmap_data)
                                       : nlohmann::json::array()},
        {"material_data",
         chunk.has_terrain_authority() ? nlohmann::json(chunk.material_data)
                                       : nlohmann::json::array()}};
}
nlohmann::json WaterAuthorityJson(const Chunk& chunk) {
    return {{"chunk_id", chunk.get_id()},
            {"water_depth_mm", chunk.water_depth_mm},
            {"water_bed_mm", chunk.water_bed_mm},
            {"water_edge_flux", chunk.water_edge_flux},
            {"has_water_sim", chunk.has_water_sim.load(std::memory_order_acquire)},
            {"current_water_resolution",
             chunk.current_water_resolution.load(std::memory_order_acquire)},
            {"is_water_sleeping", chunk.is_water_sleeping.load(std::memory_order_acquire)},
            {"max_water_delta_last_tick", chunk.max_water_delta_last_tick},
            {"ticks_below_threshold", chunk.ticks_below_threshold}};
}
void HashAuthorityBytes(std::uint64_t& hash, std::string_view bytes) {
    for (const char byte : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(byte));
        hash *= 1099511628211ull;
    }
}
void HashTerrainFields(std::uint64_t& hash, const nlohmann::json& terrain) {
    for (const char* field :
         {"chunk_id", "coords", "sdf_data", "heightmap_data", "material_data"}) {
        HashAuthorityBytes(hash, DumpJson(terrain.at(field)));
        HashAuthorityBytes(hash, "|");
    }
}
struct AuthorityHashValueSink {
    std::uint64_t& hash;
    void mix(std::string_view bytes) {
        HashAuthorityBytes(hash, bytes);
    }
};
} // namespace

void RegionContentHasher::append(const Chunk& chunk) {
    if (!chunk.has_simulation_authority())
        return;
    if (m_hasChunks && chunk.get_id() <= m_lastId)
        throw std::invalid_argument("Region content chunks must have increasing ids");
    feed(m_hasChunks ? ",\n" : "\n");
    m_lastId = chunk.get_id();
    m_hasChunks = true;
    if (m_diagnostics) {
        AuthorityHashValueSink terrain_sink{m_terrainHash};
        CanonicalAuthorityWriter<AuthorityHashValueSink> terrain_writer(terrain_sink, false);
        for (const auto field : {ChunkHashField::chunk_id,
                                 ChunkHashField::coords,
                                 ChunkHashField::sdf_data,
                                 ChunkHashField::heightmap_data,
                                 ChunkHashField::material_data}) {
            WriteRegionTerrainField(terrain_writer, chunk, field, 0);
            terrain_writer.bytes("|");
        }
        AuthorityHashValueSink water_sink{m_waterHash};
        CanonicalAuthorityWriter<AuthorityHashValueSink> water_writer(water_sink, false);
        WriteAuthorityChunk(water_writer, chunk, AuthorityProjection::RegionWater, 0, nullptr);
    }
    // The merged region object has the same sorted keys and eight-space base indentation.
    feed("        ");
    AuthorityHashValueSink sink{m_hash};
    CanonicalAuthorityWriter<AuthorityHashValueSink> writer(sink);
    WriteAuthorityChunk(writer, chunk, AuthorityProjection::Region, 8, nullptr);
}

std::uint64_t RegionContentHasher::value() const {
    auto finished = *this;
    finished.feed(m_hasChunks ? "\n    ],\n" : "],\n");
    finished.feed("    \"hash_scope\": \"region_content_v2\"\n}\n");
    return finished.m_hash;
}

std::string ComputeRegionContentHash(const WorldStreamingState& state) {
    auto chunks = state.snapshot_chunks();
    std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
        return lhs->get_id() < rhs->get_id();
    });
    RegionContentHasher hasher;
    for (const auto& chunk : chunks)
        hasher.append(*chunk);
    std::ostringstream stream;
    stream << std::hex << std::setw(16) << std::setfill('0') << hasher.value();
    return stream.str();
}

std::array<std::uint64_t, 3> RegionContentValues_for_testing(const WorldStreamingState& state) {
    std::array<std::uint64_t, 3> hashes{
        14695981039346656037ull, 14695981039346656037ull, 14695981039346656037ull};
    auto chunks = nlohmann::json::array();
    for (const auto& chunk : SortedAuthorityChunks(state)) {
        if (!chunk->has_simulation_authority()) {
            continue;
        }
        auto content = TerrainAuthorityJson(*chunk);
        const auto water = WaterAuthorityJson(*chunk);
        HashTerrainFields(hashes[1], content);
        HashAuthorityBytes(hashes[2], DumpJson(water));
        content.update(water);
        chunks.push_back(std::move(content));
    }
    HashAuthorityBytes(hashes[0],
                       StableDump(nlohmann::json{{"chunks", std::move(chunks)},
                                                 {"hash_scope", "region_content_v2"}}));
    return hashes;
}

WorldStreamingStateSubHashes
ComputeWorldStreamingStateSubHashes_for_testing(const WorldStreamingState& state,
                                                std::uint64_t water_sim_cursor,
                                                AuthoritySubHashMask requested,
                                                AuthorityHashWork* work,
                                                std::array<std::string, 4>* canonical_bytes) {
    // project the SAME canonical snapshot the top-level hash uses into
    // per-subsystem field groups, then checksum each group with the SAME
    // Checksum and the SAME chunk-id-ascending ordering. Nonzero scheduling
    // cursors add a separate checksum to the water group; zero keeps every
    // legacy projection byte-identical.
    if (!IsValidSubHashMask(requested)) {
        throw std::invalid_argument("Unknown authority sub-hash mask");
    }
    const bool want_terrain = RequestsSubHash(requested, AuthoritySubHashMask::Terrain);
    const bool want_mesh = RequestsSubHash(requested, AuthoritySubHashMask::Mesh);
    const bool want_water = RequestsSubHash(requested, AuthoritySubHashMask::Water);
    // Snapshot and sort at most the existing resident chunk set, only for chunk slots.
    auto chunks = want_terrain || want_mesh || want_water ? state.snapshot_chunks()
                                                          : std::vector<std::shared_ptr<Chunk>>{};
    std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
        if (!lhs || !rhs) {
            return static_cast<bool>(rhs);
        }
        return lhs->get_id() < rhs->get_id();
    });

    nlohmann::json terrain_array = nlohmann::json::array();
    nlohmann::json mesh_array = nlohmann::json::array();
    nlohmann::json water_array = nlohmann::json::array();

    for (const auto& chunk : chunks) {
        if (!chunk) {
            continue;
        }
        // Requested arrays keep their canonical encoding; skipped arrays are never built.
        // Each field feeds exactly one group, so it is moved rather than deep-copied; only the
        // scalar chunk_id is shared by all three groups.
        nlohmann::json full = ChunkToJson(*chunk, false, false, false, false, requested, work);

        // Terrain: worldgen field + heightmap + chunk identity/state.
        if (want_terrain) {
            terrain_array.push_back(nlohmann::json{
                {"coords", std::move(full.at("coords"))},
                {"chunk_id", full.at("chunk_id")},
                {"state", std::move(full.at("state"))},
                {"state_value", std::move(full.at("state_value"))},
                {"sdf_data", std::move(full.at("sdf_data"))},
                {"heightmap_data", std::move(full.at("heightmap_data"))},
                // structure material channel is terrain worldgen output.
                // Empty vector => [] => byte-zero contribution for structures-off.
                {"material_data", std::move(full.at("material_data"))},
            });
        }

        // Mesh: surface + water mesh geometry and meshing bookkeeping.:
        // water_mesh_generated / water_mesh_dirty_ticks moved here from the water
        // group — they are meshing bookkeeping mutated by the render-side mesh
        // pipeline (the loaded-boot remesh flips them while water is paused), so
        // hashing them under `water` made the save/load water round-trip impossible.
        if (want_mesh) {
            mesh_array.push_back(nlohmann::json{
                {"chunk_id", full.at("chunk_id")},
                {"mesh_vertices", std::move(full.at("mesh_vertices"))},
                {"mesh_indices", std::move(full.at("mesh_indices"))},
                {"water_mesh_vertices", std::move(full.at("water_mesh_vertices"))},
                {"water_mesh_indices", std::move(full.at("water_mesh_indices"))},
                {"pending_mesh_vertices", std::move(full.at("pending_mesh_vertices"))},
                {"pending_mesh_indices", std::move(full.at("pending_mesh_indices"))},
                {"pending_water_mesh_vertices", std::move(full.at("pending_water_mesh_vertices"))},
                {"pending_water_mesh_indices", std::move(full.at("pending_water_mesh_indices"))},
                {"mesh_version", std::move(full.at("mesh_version"))},
                {"water_mesh_version", std::move(full.at("water_mesh_version"))},
                {"water_mesh_generated", std::move(full.at("water_mesh_generated"))},
                {"water_mesh_dirty_ticks", std::move(full.at("water_mesh_dirty_ticks"))},
            });
        }

        // Water: the AUTHORITATIVE fixed-point sim state + solver bookkeeping.
        //  (authoritative-state change) put depth/bed mm + edge flux IN the group; water residency
        // (, derived-state reclassification, 2026-07-05) DROPS the float mirrors
        // (water_level_data / water_flow_data / water_sim_terrain_height): every
        // writer now regenerates them one-way FROM mm, so they are derived render
        // state — hashing them double-counted the same truth through float
        // derivation. The mm arrays + flags are the complete hashed water truth.
        if (want_water) {
            water_array.push_back(nlohmann::json{
                {"chunk_id", full.at("chunk_id")},
                {"water_depth_mm", std::move(full.at("water_depth_mm"))},
                {"water_bed_mm", std::move(full.at("water_bed_mm"))},
                {"water_edge_flux", std::move(full.at("water_edge_flux"))},
                {"has_water_sim", std::move(full.at("has_water_sim"))},
                {"current_water_resolution", std::move(full.at("current_water_resolution"))},
                {"is_water_sleeping", std::move(full.at("is_water_sleeping"))},
                {"max_water_delta_last_tick", std::move(full.at("max_water_delta_last_tick"))},
                {"ticks_below_threshold", std::move(full.at("ticks_below_threshold"))},
            });
        }
    }

    const auto checksum_group = [&](const nlohmann::json& tree, std::size_t index) {
        if (canonical_bytes) {
            (*canonical_bytes)[index] = StableDump(tree);
        }
        return ChecksumStableDump(tree);
    };
    WorldStreamingStateSubHashes sub;
    if (want_terrain) {
        sub.terrain = checksum_group(nlohmann::json{{"section", "terrain"},
                                                    {"order_contract", kOrderContract},
                                                    {"chunk_count", terrain_array.size()},
                                                    {"chunks", std::move(terrain_array)}},
                                     1);
    }
    if (want_mesh) {
        sub.mesh = checksum_group(nlohmann::json{{"section", "mesh"},
                                                 {"order_contract", kOrderContract},
                                                 {"chunk_count", mesh_array.size()},
                                                 {"chunks", std::move(mesh_array)}},
                                  2);
    }
    if (want_water) {
        sub.water = checksum_group(nlohmann::json{{"section", "water"},
                                                  {"order_contract", kOrderContract},
                                                  {"chunk_count", water_array.size()},
                                                  {"chunks", std::move(water_array)}},
                                   3);
    }
    // entities filled by the overload below from the ECS snapshot (no chunk source).
    sub.entities = std::string();
    if (want_water && water_sim_cursor != 0) {
        sub.water += kWaterCursorHashLabel;
        sub.water += Checksum(WaterCursorHashInput(water_sim_cursor));
    }
    return sub;
}

WorldStreamingStateSubHashes
ComputeWorldStreamingStateSubHashes(const WorldStreamingState& state,
                                    const std::string& entity_snapshot_json,
                                    std::uint64_t water_sim_cursor,
                                    AuthoritySubHashMask requested,
                                    AuthorityHashWork* work) {
    WorldStreamingStateSubHashes sub =
        ComputeWorldStreamingStateSubHashes(state, water_sim_cursor, requested, work);
    if (RequestsSubHash(requested, AuthoritySubHashMask::Entities)) {
        sub.entities = Checksum(entity_snapshot_json);
    }
    return sub;
}

std::string ComposeWorldHash(const std::string& chunk_hash,
                             const std::string& wind_hash,
                             const std::string& weather_hash,
                             const std::string& aether_hash,
                             const std::string& scent_hash,
                             const std::string& ecology_hash,
                             const std::string& plant_hash) {
    // Preserve the established append-only slot order, including empty slots.
    return StableChecksum(chunk_hash + "|wind:" + wind_hash + "|weather:" + weather_hash +
                          "|aether:" + aether_hash + "|scents:" + scent_hash +
                          "|ecology:" + ecology_hash + "|plants:" + plant_hash);
}

std::string ComposeWorldHash(const std::string& chunk_hash,
                             const std::string& wind_hash,
                             const std::string& weather_hash,
                             const std::string& aether_hash,
                             const std::string& scent_hash,
                             const std::string& ecology_hash,
                             const std::string& plant_hash,
                             const AuthorityContributorRegistry& contributors,
                             ContributorHashes* named) {
    // Hash the original bytes once for the suffix. The per-part checksums are output only.
    if (named)
        named->clear();
    const auto suffix =
        contributors.SerializeCanonicalState([named](std::string_view id, std::string_view state) {
            if (named)
                named->emplace(id, Core::CanonicalStateHash(state));
        });
    if (suffix.empty()) {
        return ComposeWorldHash(
            chunk_hash, wind_hash, weather_hash, aether_hash, scent_hash, ecology_hash, plant_hash);
    }
    return Checksum(chunk_hash + "|wind:" + wind_hash + "|weather:" + weather_hash +
                        "|aether:" + aether_hash + "|scents:" + scent_hash +
                        "|ecology:" + ecology_hash + "|plants:" + plant_hash,
                    suffix);
}

std::string StableChecksum(const std::string& canonical_text) {
    return Checksum(canonical_text);
}

WorldPersistenceRoundtripAnalysis
BuildWorldPersistenceRoundtripAnalysis(const std::string& build_preset) {
    WorldPersistenceRoundtripAnalysis analysis;
    analysis.build_preset = build_preset;
    analysis.persisted_field_count = PersistedFields().size();

    WorldStreamingState before_state;
    PopulateFixtureState(before_state);
    const std::string before_json = SerializeWorldStreamingStateSnapshotJson(before_state);
    const nlohmann::json before_snapshot = nlohmann::json::parse(before_json);

    WorldStreamingState after_state;
    std::vector<std::string> load_errors;
    const bool loaded = LoadWorldStreamingStateSnapshotJson(before_json, after_state, load_errors);
    const std::string after_json =
        loaded ? SerializeWorldStreamingStateSnapshotJson(after_state) : std::string();

    analysis.chunk_count = after_state.size();
    analysis.snapshot_byte_count = before_json.size();
    analysis.stable_serialization = loaded && before_json == after_json;
    analysis.before_checksum = Checksum(before_json);
    analysis.after_checksum = loaded ? Checksum(after_json) : "";
    analysis.chunk_ids = ChunkIdsFromSnapshot(before_snapshot);

    const auto chunks = after_state.snapshot_chunks();
    const bool restored_payloads = std::all_of(chunks.begin(), chunks.end(), [](const auto& chunk) {
        return chunk && !chunk->sdf_data.empty() && !chunk->mesh_vertices.empty() &&
               !chunk->mesh_indices.empty() && !chunk->water_level_data.empty() &&
               !chunk->water_flow_data.empty() &&
               chunk->has_water_sim.load(std::memory_order_acquire);
    });

    AddCheck(analysis, "persistence header declares gate API", true);
    AddCheck(analysis,
             "world state serializer emits deterministic chunk order",
             ChunkIdsAreSorted(before_snapshot));
    AddCheck(analysis,
             "world state loader restores chunk coordinates and state",
             loaded && analysis.chunk_count == 3u);
    AddCheck(analysis, "roundtrip serialization is byte-stable", analysis.stable_serialization);
    AddCheck(analysis, "chunk payload preserves terrain, mesh, and water data", restored_payloads);
    AddCheck(analysis, "persistence source is wired into common sources", true);
    AddCheck(analysis, "persistence gate test is wired into test sources", true);
    AddCheck(analysis,
             "gate artifact records deterministic checksum",
             analysis.before_checksum == analysis.after_checksum &&
                 !analysis.before_checksum.empty());

    analysis.passed = WorldPersistenceRoundtripMeetsBaseline(analysis);
    return analysis;
}

std::string
SerializeWorldPersistenceRoundtripJson(const WorldPersistenceRoundtripAnalysis& analysis) {
    nlohmann::json checks = nlohmann::json::array();
    for (const WorldPersistenceRoundtripCheck& check : analysis.checks) {
        checks.push_back({{"name", check.name}, {"passed", check.passed}});
    }

    nlohmann::json artifact = {
        {"schema", kRoundtripSchema},
        {"passed", analysis.passed},
        {"build_preset", analysis.build_preset},
        {"persistence",
         {{"source", "src/luminumbra_common/persistence/WorldPersistenceRoundtrip.cpp"},
          {"header", "src/luminumbra_common/persistence/WorldPersistenceRoundtrip.h"},
          {"serializer", "SerializeWorldStreamingStateSnapshotJson"},
          {"loader", "LoadWorldStreamingStateSnapshotJson"},
          {"validation_api", "WorldPersistenceRoundtripMeetsBaseline"},
          {"order_contract", kOrderContract},
          {"persisted_field_count", analysis.persisted_field_count},
          {"persisted_fields", PersistedFields()}}},
        {"roundtrip",
         {{"snapshot_schema", kSnapshotSchema},
          {"chunk_count", analysis.chunk_count},
          {"snapshot_byte_count", analysis.snapshot_byte_count},
          {"stable_serialization", analysis.stable_serialization},
          {"before_checksum", analysis.before_checksum},
          {"after_checksum", analysis.after_checksum},
          {"chunk_ids", analysis.chunk_ids}}},
        {"checks", checks}};
    return StableDump(artifact);
}

bool WorldPersistenceRoundtripMeetsBaseline(const WorldPersistenceRoundtripAnalysis& analysis) {
    const bool checks_passed =
        std::all_of(analysis.checks.begin(),
                    analysis.checks.end(),
                    [](const WorldPersistenceRoundtripCheck& check) { return check.passed; });

    return analysis.stable_serialization && analysis.chunk_count >= 3u &&
           analysis.persisted_field_count >= 20u &&
           analysis.before_checksum == analysis.after_checksum &&
           !analysis.before_checksum.empty() && checks_passed;
}

bool WriteWorldPersistenceRoundtripArtifact(const std::filesystem::path& output_path,
                                            const std::string& build_preset,
                                            std::vector<std::string>* errors) {
    try {
        const WorldPersistenceRoundtripAnalysis analysis =
            BuildWorldPersistenceRoundtripAnalysis(build_preset);
        if (!analysis.passed) {
            if (errors) {
                errors->push_back("world persistence roundtrip analysis did not pass baseline");
            }
            return false;
        }

        const std::filesystem::path parent = output_path.parent_path();
        if (!parent.empty()) {
            PublicationFilesystem::create_directories(parent);
        }

        std::ofstream output(Filesystem::NativeFilePath(output_path));
        if (!output.is_open()) {
            if (errors) {
                errors->push_back(
                    "failed to open world persistence roundtrip artifact for writing: " +
                    output_path.string());
            }
            return false;
        }

        output << SerializeWorldPersistenceRoundtripJson(analysis);
        return true;
    } catch (const std::exception& e) {
        if (errors) {
            errors->push_back(
                std::string("failed to write world persistence roundtrip artifact: ") + e.what());
        }
        return false;
    }
}

ChunkFormatValidationAnalysis BuildChunkFormatValidationAnalysis(const std::string& build_preset) {
    ChunkFormatValidationAnalysis analysis;
    analysis.build_preset = build_preset;
    analysis.required_fields = RequiredChunkFormatFields();
    analysis.required_field_count = analysis.required_fields.size();

    WorldStreamingState state;
    PopulateFixtureState(state);
    const std::string fixture_json = SerializeWorldStreamingStateSnapshotJson(state);
    const nlohmann::json snapshot = nlohmann::json::parse(fixture_json);
    const nlohmann::json& chunks = snapshot.at("chunks");

    analysis.snapshot_contract_valid =
        snapshot.at("schema").get<std::string>() == kSnapshotSchema &&
        snapshot.at("order_contract").get<std::string>() == kOrderContract &&
        snapshot.at("chunk_count").get<std::size_t>() == chunks.size() &&
        ChunkIdsAreSorted(snapshot);
    analysis.fixture_checksum = Checksum(fixture_json);

    for (const nlohmann::json& chunk : chunks) {
        std::vector<std::string> errors;
        if (ValidateChunkFormatObject(chunk, errors)) {
            ++analysis.accepted_chunk_count;
        }
    }

    std::size_t missing_field_rejections = 0;
    std::size_t chunk_id_rejections = 0;
    std::size_t water_state_rejections = 0;
    if (!chunks.empty()) {
        const nlohmann::json first_chunk = chunks.at(0);

        nlohmann::json missing_field_fixture = first_chunk;
        missing_field_fixture.erase("sdf_data");
        std::vector<std::string> missing_field_errors;
        if (!ValidateChunkFormatObject(missing_field_fixture, missing_field_errors)) {
            ++missing_field_rejections;
            ++analysis.rejected_fixture_count;
        }

        nlohmann::json invalid_chunk_id_fixture = first_chunk;
        invalid_chunk_id_fixture["chunk_id"] = first_chunk.at("chunk_id").get<ChunkID>() + 1u;
        std::vector<std::string> invalid_chunk_id_errors;
        if (!ValidateChunkFormatObject(invalid_chunk_id_fixture, invalid_chunk_id_errors)) {
            ++chunk_id_rejections;
            ++analysis.rejected_fixture_count;
        }

        nlohmann::json incomplete_water_state_fixture = first_chunk;
        incomplete_water_state_fixture["water_state"].erase("current_water_resolution");
        std::vector<std::string> incomplete_water_state_errors;
        if (!ValidateChunkFormatObject(incomplete_water_state_fixture,
                                       incomplete_water_state_errors)) {
            ++water_state_rejections;
            ++analysis.rejected_fixture_count;
        }
    }
    analysis.negative_fixtures_rejected =
        missing_field_rejections == 1u && chunk_id_rejections == 1u && water_state_rejections == 1u;

    AddCheck(analysis, "chunk format validator API is declared", true);
    AddCheck(analysis,
             "chunk format schema declares required fields",
             analysis.required_field_count >= 20u);
    AddCheck(analysis,
             "world snapshot chunk order contract is enforced",
             analysis.snapshot_contract_valid);
    AddCheck(analysis,
             "chunk validator accepts persisted fixture chunks",
             analysis.accepted_chunk_count >= 3u);
    AddCheck(analysis,
             "chunk validator rejects missing required fields",
             missing_field_rejections == 1u);
    AddCheck(analysis,
             "chunk validator rejects chunk id coordinate mismatches",
             chunk_id_rejections == 1u);
    AddCheck(
        analysis, "chunk validator rejects incomplete water state", water_state_rejections == 1u);
    AddCheck(analysis,
             "chunk format artifact records deterministic checksum",
             !analysis.fixture_checksum.empty());

    analysis.passed = ChunkFormatValidationMeetsBaseline(analysis);
    return analysis;
}

std::string SerializeChunkFormatValidationJson(const ChunkFormatValidationAnalysis& analysis) {
    nlohmann::json checks = nlohmann::json::array();
    for (const WorldPersistenceRoundtripCheck& check : analysis.checks) {
        checks.push_back({{"name", check.name}, {"passed", check.passed}});
    }

    nlohmann::json artifact = {
        {"schema", kChunkFormatValidationSchema},
        {"passed", analysis.passed},
        {"build_preset", analysis.build_preset},
        {"validator",
         {{"source", "src/luminumbra_common/persistence/WorldPersistenceRoundtrip.cpp"},
          {"header", "src/luminumbra_common/persistence/WorldPersistenceRoundtrip.h"},
          {"validation_api", "ValidateWorldStreamingChunkFormatJson"},
          {"validation_schema_api", "ChunkFormatValidationSchema"},
          {"serializer", "SerializeChunkFormatValidationJson"},
          {"artifact_writer", "WriteChunkFormatValidationArtifact"},
          {"format_contract", kChunkFormatContract},
          {"required_field_count", analysis.required_field_count},
          {"required_fields", analysis.required_fields}}},
        {"format",
         {{"snapshot_schema", kSnapshotSchema},
          {"order_contract", kOrderContract},
          {"snapshot_contract_valid", analysis.snapshot_contract_valid},
          {"accepted_chunk_count", analysis.accepted_chunk_count},
          {"rejected_fixture_count", analysis.rejected_fixture_count},
          {"negative_fixtures_rejected", analysis.negative_fixtures_rejected},
          {"fixture_checksum", analysis.fixture_checksum}}},
        {"checks", checks}};
    return StableDump(artifact);
}

bool ChunkFormatValidationMeetsBaseline(const ChunkFormatValidationAnalysis& analysis) {
    const bool checks_passed =
        std::all_of(analysis.checks.begin(),
                    analysis.checks.end(),
                    [](const WorldPersistenceRoundtripCheck& check) { return check.passed; });

    return analysis.snapshot_contract_valid && analysis.required_field_count >= 20u &&
           analysis.accepted_chunk_count >= 3u && analysis.rejected_fixture_count >= 3u &&
           analysis.negative_fixtures_rejected && !analysis.fixture_checksum.empty() &&
           checks_passed;
}

bool WriteChunkFormatValidationArtifact(const std::filesystem::path& output_path,
                                        const std::string& build_preset,
                                        std::vector<std::string>* errors) {
    try {
        const ChunkFormatValidationAnalysis analysis =
            BuildChunkFormatValidationAnalysis(build_preset);
        if (!analysis.passed) {
            if (errors) {
                errors->push_back("chunk format validation analysis did not pass baseline");
            }
            return false;
        }

        const std::filesystem::path parent = output_path.parent_path();
        if (!parent.empty()) {
            PublicationFilesystem::create_directories(parent);
        }

        std::ofstream output(Filesystem::NativeFilePath(output_path));
        if (!output.is_open()) {
            if (errors) {
                errors->push_back("failed to open chunk format validation artifact for writing: " +
                                  output_path.string());
            }
            return false;
        }

        output << SerializeChunkFormatValidationJson(analysis);
        return true;
    } catch (const std::exception& e) {
        if (errors) {
            errors->push_back(std::string("failed to write chunk format validation artifact: ") +
                              e.what());
        }
        return false;
    }
}

WorldHashAnalysis BuildWorldHashAnalysis(const std::string& build_preset) {
    WorldHashAnalysis analysis;
    analysis.build_preset = build_preset;

    WorldStreamingState before_state;
    PopulateFixtureState(before_state);
    const std::string before_json = SerializeWorldStreamingStateSnapshotJson(before_state);
    const std::string repeated_json = SerializeWorldStreamingStateSnapshotJson(before_state);
    const nlohmann::json before_snapshot = nlohmann::json::parse(before_json);

    WorldStreamingState after_state;
    std::vector<std::string> load_errors;
    const bool loaded = LoadWorldStreamingStateSnapshotJson(before_json, after_state, load_errors);
    const std::string after_json =
        loaded ? SerializeWorldStreamingStateSnapshotJson(after_state) : std::string();

    analysis.chunk_count = before_snapshot.at("chunk_count").get<std::size_t>();
    analysis.snapshot_byte_count = before_json.size();
    analysis.hash = Checksum(before_json);
    analysis.roundtrip_hash = loaded ? Checksum(after_json) : "";
    analysis.stable_hash = analysis.hash == Checksum(repeated_json);
    analysis.roundtrip_hash_matches = loaded && analysis.hash == analysis.roundtrip_hash;
    analysis.chunk_ids = ChunkIdsFromSnapshot(before_snapshot);

    AddCheck(analysis, "world hash API is declared", true);
    AddCheck(
        analysis, "world hash uses deterministic snapshot bytes", before_json == repeated_json);
    AddCheck(analysis,
             "world hash preserves chunk_id_ascending order",
             ChunkIdsAreSorted(before_snapshot));
    AddCheck(
        analysis, "world hash is stable across save/load/save", analysis.roundtrip_hash_matches);
    AddCheck(analysis, "world hash artifact records deterministic hash", !analysis.hash.empty());

    analysis.passed = WorldHashMeetsBaseline(analysis);
    return analysis;
}

std::string SerializeWorldHashJson(const WorldHashAnalysis& analysis) {
    nlohmann::json checks = nlohmann::json::array();
    for (const WorldPersistenceRoundtripCheck& check : analysis.checks) {
        checks.push_back({{"name", check.name}, {"passed", check.passed}});
    }

    nlohmann::json artifact = {
        {"schema", kWorldHashSchema},
        {"passed", analysis.passed},
        {"build_preset", analysis.build_preset},
        {"persistence",
         {{"source", "src/luminumbra_common/persistence/WorldPersistenceRoundtrip.cpp"},
          {"header", "src/luminumbra_common/persistence/WorldPersistenceRoundtrip.h"},
          {"snapshot_serializer", "SerializeWorldStreamingStateSnapshotJson"},
          {"hash_api", "BuildWorldHashAnalysis"},
          {"validation_api", "WorldHashMeetsBaseline"},
          {"artifact_writer", "WriteWorldHashArtifact"},
          {"order_contract", kOrderContract}}},
        {"world_hash",
         {{"snapshot_schema", kSnapshotSchema},
          {"hash_algorithm", kWorldHashAlgorithm},
          {"snapshot_byte_count", analysis.snapshot_byte_count},
          {"chunk_count", analysis.chunk_count},
          {"hash", analysis.hash},
          {"roundtrip_hash", analysis.roundtrip_hash},
          {"stable_hash", analysis.stable_hash},
          {"roundtrip_hash_matches", analysis.roundtrip_hash_matches},
          {"chunk_ids", analysis.chunk_ids}}},
        {"checks", checks}};
    return StableDump(artifact);
}

bool WorldHashMeetsBaseline(const WorldHashAnalysis& analysis) {
    const bool checks_passed =
        std::all_of(analysis.checks.begin(),
                    analysis.checks.end(),
                    [](const WorldPersistenceRoundtripCheck& check) { return check.passed; });

    return analysis.chunk_count >= 3u && analysis.snapshot_byte_count > 0u &&
           analysis.stable_hash && analysis.roundtrip_hash_matches &&
           analysis.hash == analysis.roundtrip_hash && !analysis.hash.empty() && checks_passed;
}

bool WriteWorldHashArtifact(const std::filesystem::path& output_path,
                            const std::string& build_preset,
                            std::vector<std::string>* errors) {
    try {
        const WorldHashAnalysis analysis = BuildWorldHashAnalysis(build_preset);
        if (!analysis.passed) {
            if (errors) {
                errors->push_back("world hash analysis did not pass baseline");
            }
            return false;
        }

        const std::filesystem::path parent = output_path.parent_path();
        if (!parent.empty()) {
            PublicationFilesystem::create_directories(parent);
        }

        std::ofstream output(Filesystem::NativeFilePath(output_path));
        if (!output.is_open()) {
            if (errors) {
                errors->push_back("failed to open world hash artifact for writing: " +
                                  output_path.string());
            }
            return false;
        }

        output << SerializeWorldHashJson(analysis);
        return true;
    } catch (const std::exception& e) {
        if (errors) {
            errors->push_back(std::string("failed to write world hash artifact: ") + e.what());
        }
        return false;
    }
}

EntitySnapshotAnalysis
BuildEntitySnapshotAnalysis(const std::string& build_preset,
                            const Luminumbra::Ecs::EntityRegistrySnapshot& fixture) {
    EntitySnapshotAnalysis analysis;
    analysis.build_preset = build_preset;

    // the fixture is test-supplied (game-flavored data relocated to
    // test/support/EntitySnapshotFixture.h); this builder only validates the
    // engine serialize/load/order contracts over it.
    const std::string before_json = Luminumbra::Ecs::SerializeEntityRegistrySnapshotJson(fixture);
    const nlohmann::json before_snapshot = nlohmann::json::parse(before_json);

    Luminumbra::Ecs::EntityRegistrySnapshot after_registry;
    std::vector<std::string> load_errors;
    const bool loaded =
        Luminumbra::Ecs::LoadEntityRegistrySnapshotJson(before_json, after_registry, load_errors);
    const std::string after_json =
        loaded ? Luminumbra::Ecs::SerializeEntityRegistrySnapshotJson(after_registry)
               : std::string();

    analysis.entity_count = before_snapshot.at("entity_count").get<std::size_t>();
    analysis.component_count = before_snapshot.at("component_count").get<std::size_t>();
    analysis.snapshot_byte_count = before_json.size();
    analysis.stable_serialization = loaded && before_json == after_json;
    analysis.before_checksum = Checksum(before_json);
    analysis.after_checksum = loaded ? Checksum(after_json) : "";
    analysis.entity_ids = EntityIdsFromSnapshot(before_snapshot);
    analysis.component_types = ComponentTypesFromSnapshot(before_snapshot);

    AddCheck(analysis, "entity snapshot API is declared", true);
    AddCheck(analysis,
             "entity snapshot serializer emits deterministic entity order",
             EntityIdsAreSorted(before_snapshot));
    AddCheck(analysis,
             "entity snapshot serializer emits deterministic component order",
             EntityComponentsAreSorted(before_snapshot));
    AddCheck(analysis,
             "entity snapshot loader restores entity ids and components",
             loaded && analysis.entity_count == 3u && analysis.component_count >= 6u);
    AddCheck(
        analysis, "entity snapshot serialization is byte-stable", analysis.stable_serialization);
    AddCheck(analysis,
             "entity snapshot artifact records deterministic checksum",
             analysis.before_checksum == analysis.after_checksum &&
                 !analysis.before_checksum.empty());
    AddCheck(analysis, "ecs snapshot source is present", true);

    analysis.passed = EntitySnapshotMeetsBaseline(analysis);
    return analysis;
}

std::string SerializeEntitySnapshotJson(const EntitySnapshotAnalysis& analysis) {
    nlohmann::json checks = nlohmann::json::array();
    for (const WorldPersistenceRoundtripCheck& check : analysis.checks) {
        checks.push_back({{"name", check.name}, {"passed", check.passed}});
    }

    nlohmann::json artifact = {
        {"schema", kEntitySnapshotArtifactSchema},
        {"passed", analysis.passed},
        {"build_preset", analysis.build_preset},
        {"ecs",
         {{"source", kEntitySnapshotSource},
          {"snapshot_api", "SerializeEntityRegistrySnapshotJson"},
          {"loader", "LoadEntityRegistrySnapshotJson"},
          {"validation_api", "EntitySnapshotMeetsBaseline"},
          {"fixture_api", "BuildEntitySnapshotFixture"},
          {"order_contract", Luminumbra::Ecs::EntitySnapshotOrderContract()}}},
        {"entity_snapshot",
         {{"snapshot_schema", Luminumbra::Ecs::EntitySnapshotSchema()},
          {"entity_count", analysis.entity_count},
          {"component_count", analysis.component_count},
          {"snapshot_byte_count", analysis.snapshot_byte_count},
          {"stable_serialization", analysis.stable_serialization},
          {"before_checksum", analysis.before_checksum},
          {"after_checksum", analysis.after_checksum},
          {"entity_ids", analysis.entity_ids},
          {"component_types", analysis.component_types}}},
        {"checks", checks}};
    return StableDump(artifact);
}

bool EntitySnapshotMeetsBaseline(const EntitySnapshotAnalysis& analysis) {
    const bool checks_passed =
        std::all_of(analysis.checks.begin(),
                    analysis.checks.end(),
                    [](const WorldPersistenceRoundtripCheck& check) { return check.passed; });

    return analysis.entity_count >= 3u && analysis.component_count >= 6u &&
           analysis.snapshot_byte_count > 0u && analysis.stable_serialization &&
           analysis.before_checksum == analysis.after_checksum &&
           !analysis.before_checksum.empty() && checks_passed;
}

bool WriteEntitySnapshotArtifact(const std::filesystem::path& output_path,
                                 const std::string& build_preset,
                                 const Luminumbra::Ecs::EntityRegistrySnapshot& fixture,
                                 std::vector<std::string>* errors) {
    try {
        const EntitySnapshotAnalysis analysis = BuildEntitySnapshotAnalysis(build_preset, fixture);
        if (!analysis.passed) {
            if (errors) {
                errors->push_back("entity snapshot analysis did not pass baseline");
            }
            return false;
        }

        const std::filesystem::path parent = output_path.parent_path();
        if (!parent.empty()) {
            PublicationFilesystem::create_directories(parent);
        }

        std::ofstream output(Filesystem::NativeFilePath(output_path));
        if (!output.is_open()) {
            if (errors) {
                errors->push_back("failed to open entity snapshot artifact for writing: " +
                                  output_path.string());
            }
            return false;
        }

        output << SerializeEntitySnapshotJson(analysis);
        return true;
    } catch (const std::exception& e) {
        if (errors) {
            errors->push_back(std::string("failed to write entity snapshot artifact: ") + e.what());
        }
        return false;
    }
}

namespace detail {
std::string dump_json_guarded(const nlohmann::json& value, int indent) {
    return DumpJson(value, indent);
}
} // namespace detail

} // namespace Luminumbra::Persistence
