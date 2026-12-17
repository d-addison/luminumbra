#include "PlayerAvatar.h"
#include "body/BodyStep.h"
#include "persistence/WorldSaveService.h"
#include "replay/BodyTickRecord.h"

#include "../components/CoreComponents.h"
#include "../core/DeterministicMath.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>

namespace Luminumbra::World {

namespace {
// Quantize a world-unit length to integer millimetres (deterministic, formatting-
// independent hash input). std::lround is bit-stable for the finite values here.
std::int64_t to_mm(float v) {
    return static_cast<std::int64_t>(std::lround(static_cast<double>(v) * 1000.0));
}
} // namespace

Vec3 DeterministicAvatarSpawnOffset(std::uint32_t player_id) {
    if (player_id == 0) {
        return Vec3(0.0f);
    }
    // Phyllotaxis ("sunflower") layout: angle = id * golden angle, radius grows
    // as sqrt(id) * spacing so the points fan out evenly with no overlap. PURE.
    constexpr float kGoldenAngle = 2.39996323f; // radians (137.5 degrees)
    constexpr float kSpacingM = 4.0f;           // ~4 m between adjacent avatars
    const float angle = static_cast<float>(player_id) * kGoldenAngle;
    // DeterministicMath:: (not libm) so the spawn layout is cross-platform
    // bit-stable: this offset feeds avatar position -> the `entities` world_hash.
    const float radius = kSpacingM * DeterministicMath::Sqrt(static_cast<float>(player_id));
    return Vec3(
        radius * DeterministicMath::Cos(angle), 0.0f, radius * DeterministicMath::Sin(angle));
}

Ecs::EntityRegistrySnapshot BuildAvatarEntitySnapshot(const std::vector<PlayerAvatar>& avatars) {
    Ecs::EntityRegistrySnapshot snapshot;
    snapshot.entities.reserve(avatars.size());
    for (const PlayerAvatar& a : avatars) {
        Ecs::EntitySnapshotRecord record;
        record.entity_id = static_cast<std::uint64_t>(a.player_id);
        record.name = "player_avatar";

        Ecs::EntityComponentSnapshot component;
        component.type = "PlayerAvatar";
        component.data = nlohmann::json{
            {"player_id", a.player_id},
            // Fixed-point millimetres / milli-radians: deterministic + float-
            // formatting independent (the bit-reproducible `entities` sub-hash).
            {"px_mm", to_mm(a.position.x)},
            {"py_mm", to_mm(a.position.y)},
            {"pz_mm", to_mm(a.position.z)},
            {"facing_mrad",
             static_cast<std::int64_t>(std::lround(static_cast<double>(a.facing) * 1000.0))},
            {"vx_mm_s", to_mm(a.velocity.x)},
            {"vy_mm_s", to_mm(a.velocity.y)},
            {"vz_mm_s", to_mm(a.velocity.z)},
        };
        record.components.push_back(std::move(component));
        snapshot.entities.push_back(std::move(record));
    }
    // SerializeEntityRegistrySnapshotJson sorts by the contract, but sort here too
    // so any direct consumer sees the canonical order.
    Ecs::SortEntityRegistrySnapshot(snapshot);
    return snapshot;
}

std::string BuildSessionEntityProjection(const std::vector<PlayerAvatar>& avatars,
                                         const luminumbra::body::BodyRegistry& roster,
                                         const luminumbra::body::BodyStepResult& step,
                                         const Replay::BodyReplayBoot* boot) {
    namespace body = ::luminumbra::body;
    auto projection = Ecs::SerializeEntityRegistrySnapshotJson(BuildAvatarEntitySnapshot(avatars));
    if (roster.empty())
        return projection;
    if (roster.size() > Replay::kBodyReplayOwners)
        throw Persistence::AuthorityCaptureRefused();

    // The avatar JSON is self-delimiting. The remaining binary fields are
    // explicitly sized. Body keys use the same ordering as the step.
    projection += "|body.v1|";
    const auto number = [&](std::uint64_t value) {
        for (unsigned i = 0; i < 8; ++i)
            projection.push_back(static_cast<char>((value >> (8 * i)) & 255));
    };
    const auto key = [&](const body::BodyKey& id) {
        number(static_cast<std::uint8_t>(id.kind));
        number(id.id);
        number(id.generation);
    };
    const auto block = [&](const std::vector<std::uint8_t>& bytes) {
        if (bytes.empty())
            throw Persistence::AuthorityCaptureRefused();
        number(bytes.size());
        projection.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    if (boot)
        block(Replay::EncodeBodyBoot(*boot));
    else
        number(0);
    number(roster.size());
    const auto& published = step.published;
    for (const auto index : roster.SortedIndices()) {
        const auto& entry = roster.entries()[index];
        const auto& state = entry.ledger.state();
        std::vector<std::uint8_t> bytes;
        if (!body::EncodeState(state, bytes).ok())
            throw Persistence::AuthorityCaptureRefused();
        block(bytes);
        number(entry.pending.size());
        for (const auto& impulse : entry.pending) {
            number(impulse.tick);
            key(impulse.source);
            for (const auto delta : impulse.delta_mm_s)
                number(static_cast<std::uint32_t>(delta));
        }
        const auto found = std::ranges::find(published, state.key, &body::BodyPublication::key);
        number(found != published.end());
        if (found == published.end())
            continue;
        // Keep contact geometry and solver results, exclude presentation poses.
        const auto hit = [&](const body::SweepHit& contact) {
            number(body::TargetDigest(contact.target));
            number(contact.toi);
            number(static_cast<std::uint8_t>(contact.priority));
            number(contact.role);
            number(contact.shape);
            for (auto normal : contact.normal)
                number(static_cast<std::uint16_t>(normal));
            for (auto point : contact.point_mm)
                number(static_cast<std::uint64_t>(point));
            number(static_cast<std::uint64_t>(contact.separation_mm));
            number(static_cast<std::uint64_t>(contact.closing_mm));
        };
        number(found->contacts.size());
        for (const auto& contact : found->contacts)
            hit(contact);
        number(found->pair_contacts.size());
        for (const auto& pair : found->pair_contacts) {
            key(pair.first);
            key(pair.second);
            hit(pair.hit);
        }
    }
    std::vector<std::pair<body::BodyKey, body::BodyKey>> relations;
    if (boot) {
        for (const auto& spawn : boot->roster)
            if (spawn.parent)
                relations.emplace_back(*spawn.parent, spawn.key);
    }
    std::ranges::sort(relations, [](const auto& a, const auto& b) {
        return a.first == b.first ? body::CompareKeys(a.second, b.second) < 0
                                  : body::CompareKeys(a.first, b.first) < 0;
    });
    number(relations.size());
    for (const auto& [parent, child] : relations) {
        key(parent);
        key(child);
    }
    return projection;
}

std::vector<Net::ReplEntityState> BuildEntityReplStates(const entt::registry& registry) {
    std::vector<Net::ReplEntityState> states;
    auto view =
        registry
            .view<const Components::TransformComponent, const Components::ReplicatedComponent>();
    for (auto entity : view) {
        const auto& tf = view.get<const Components::TransformComponent>(entity);
        const auto& rep = view.get<const Components::ReplicatedComponent>(entity);
        Net::ReplEntityState s;
        s.entity_id = rep.network_id;
        s.px_mm = Net::ReplQuantPos(tf.position.x);
        s.py_mm = Net::ReplQuantPos(tf.position.y);
        s.pz_mm = Net::ReplQuantPos(tf.position.z);
        // Yaw from the transform's facing (rotate +Z forward, atan2 in the XZ plane).
        const Vec3 fwd = tf.rotation * Vec3(0.0f, 0.0f, 1.0f);
        // DeterministicMath::Atan2 (not libm) -- this yaw feeds yaw_mrad onto the
        // replication wire, so it must be cross-platform bit-stable.
        s.yaw_mrad = Net::ReplQuantAngle(DeterministicMath::Atan2(fwd.x, fwd.z));
        s.flags = rep.flags;
        s.type_id = rep.type_id;
        s.anim_state = rep.anim_state;
        s.anim_phase = rep.anim_phase;
        states.push_back(s);
    }
    // Stable order by network_id (snapshot determinism / readable diffs).
    std::sort(states.begin(),
              states.end(),
              [](const Net::ReplEntityState& a, const Net::ReplEntityState& b) {
                  return a.entity_id < b.entity_id;
              });
    return states;
}

std::vector<Net::ReplEntityState> BuildAvatarReplStates(const std::vector<PlayerAvatar>& avatars) {
    std::vector<Net::ReplEntityState> states;
    states.reserve(avatars.size());
    for (const PlayerAvatar& a : avatars) {
        Net::ReplEntityState s;
        s.entity_id = a.player_id;
        s.px_mm = Net::ReplQuantPos(a.position.x);
        s.py_mm = Net::ReplQuantPos(a.position.y);
        s.pz_mm = Net::ReplQuantPos(a.position.z);
        s.yaw_mrad = Net::ReplQuantAngle(a.facing);
        s.flags = 0; // bit0 grounded reserved (PlayerAvatar has no grounded field yet)
        states.push_back(s);
    }
    return states;
}

} // namespace Luminumbra::World
