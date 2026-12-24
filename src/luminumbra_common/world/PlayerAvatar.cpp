#include "PlayerAvatar.h"
#include "body/BodyStep.h"
#include "persistence/WorldSaveService.h"
#include "replay/BodyTickRecord.h"

#include "../components/CoreComponents.h"
#include "../core/DeterministicMath.h"
#include "../systems/PhysicsSystem.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <concepts>
#include <utility>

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

namespace {
template<std::unsigned_integral T, typename Output>
void PutScalar(Output& out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<typename Output::value_type>((value >> (8 * i)) & 255u));
}

template<std::unsigned_integral T, typename Input>
T GetScalar(const Input& in, std::size_t& at) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= std::uint64_t{static_cast<std::uint8_t>(in[at++])} << (8 * i);
    return static_cast<T>(value);
}

constexpr std::size_t kSpawnBytes = 16;
constexpr std::size_t kEntryBytes = 17;
static_assert(kSpawnBytes <= Net::kMaxSpawnBytes);
} // namespace

std::vector<std::uint8_t> EncodeAvatarSpawn(const PlayerAvatar& avatar) {
    std::vector<std::uint8_t> bytes;
    for (const float value :
         {avatar.position.x, avatar.position.y, avatar.position.z, avatar.facing})
        PutScalar(bytes, std::bit_cast<std::uint32_t>(value));
    return bytes;
}

bool DecodeAvatarSpawn(std::span<const std::uint8_t> bytes, PlayerAvatar& avatar) {
    if (bytes.size() != kSpawnBytes)
        return false;
    std::array<float, 4> values{};
    std::size_t at = 0;
    for (auto& value : values)
        value = std::bit_cast<float>(GetScalar<std::uint32_t>(bytes, at));
    if (!std::ranges::all_of(values, [](float value) { return std::isfinite(value); }))
        return false;
    avatar = {};
    avatar.position = {values[0], values[1], values[2]};
    avatar.facing = values[3];
    return true;
}

const SessionRoster::Entry* SessionRoster::Find(std::uint64_t player) const {
    const auto found = std::ranges::lower_bound(m_entries, player, {}, &Entry::player);
    return found != m_entries.end() && found->player == player ? &*found : nullptr;
}

bool SessionRoster::Adopt(std::uint64_t player, std::uint32_t avatar) {
    if (player == 0 || Find(player) || m_entries.size() >= Net::kMaxSessionPlayers ||
        std::ranges::find(m_entries, avatar, &Entry::avatar) != m_entries.end())
        return false;
    m_entries.insert(std::ranges::lower_bound(m_entries, player, {}, &Entry::player),
                     Entry{.player = player, .avatar = avatar});
    return true;
}

bool SessionRoster::Apply(const Net::SessionTickRecord& record,
                          std::vector<PlayerAvatar>& avatars,
                          Systems::PhysicsSystem& physics) {
    using Kind = Net::SessionEventKind;
    if (record.events.empty())
        return true;
    if (m_entries.size() != avatars.size() ||
        physics.avatar_character_slot_count() != avatars.size())
        return false;
    for (std::size_t i = 0; i < avatars.size(); ++i) {
        if (avatars[i].player_id != i ||
            std::ranges::find(m_entries, avatars[i].player_id, &Entry::avatar) == m_entries.end())
            return false;
    }
    auto entries = m_entries;
    std::vector<PlayerAvatar> created;
    std::vector<std::uint32_t> removed;
    std::uint64_t previous = 0;
    for (const auto& event : record.events) {
        if (event.player <= previous)
            return false;
        previous = event.player;
        const auto entry = std::ranges::find(entries, event.player, &Entry::player);
        const bool known = entry != entries.end();
        switch (event.kind) {
            case Kind::Activate: {
                PlayerAvatar avatar;
                if (known || event.player == 0 || !DecodeAvatarSpawn(event.spawn, avatar))
                    return false;
                created.push_back(avatar);
                continue;
            }
            case Kind::Suspend:
                if (!known || entry->suspended)
                    return false;
                entry->suspended = true;
                continue;
            case Kind::Resume:
                if (!known || !entry->suspended)
                    return false;
                entry->suspended = false;
                entry->epoch = event.epoch;
                continue;
            case Kind::Depart:
                if (!known)
                    return false;
                removed.push_back(entry->avatar);
                entries.erase(entry);
                continue;
        }
        return false;
    }
    if (entries.size() + created.size() >
        std::min(Net::kMaxSessionPlayers, Systems::PhysicsSystem::kSimulationOwnerBudget))
        return false;

    // Creation is the only step that can still fail. It runs first, on slots after the
    // existing ones, so a refusal can be taken back.
    const auto existing = avatars.size();
    auto next = avatars;
    for (auto& avatar : created) {
        const auto slot = physics.create_avatar_character(avatar.position);
        if (slot != next.size()) {
            if (slot != Systems::PhysicsSystem::kInvalidAvatar)
                physics.remove_avatar_character(slot);
            for (auto undo = next.size(); undo > existing; --undo)
                physics.remove_avatar_character(undo - 1);
            (void)physics.compact_avatar_characters();
            return false;
        }
        avatar.player_id = static_cast<std::uint32_t>(slot);
        next.push_back(avatar);
    }
    std::size_t at = 0;
    for (const auto& event : record.events) {
        if (event.kind == Kind::Activate)
            entries.push_back(
                {.player = event.player, .avatar = created[at++].player_id, .epoch = event.epoch});
    }
    std::ranges::sort(entries, {}, &Entry::player);
    if (!removed.empty()) {
        for (const auto slot : removed)
            physics.remove_avatar_character(slot);
        const auto order = physics.compact_avatar_characters();
        std::vector<PlayerAvatar> dense;
        for (std::size_t i = 0; i < order.size(); ++i) {
            dense.push_back(next[order[i]]);
            dense.back().player_id = static_cast<std::uint32_t>(i);
        }
        for (auto& entry : entries)
            entry.avatar = static_cast<std::uint32_t>(
                std::ranges::find(order, std::size_t{entry.avatar}) - order.begin());
        next = std::move(dense);
    }
    avatars = std::move(next);
    m_entries = std::move(entries);
    return true;
}

void SessionRoster::Capture(std::string& bytes) const {
    bytes.clear();
    PutScalar(bytes, static_cast<std::uint32_t>(m_entries.size()));
    for (const auto& entry : m_entries) {
        PutScalar(bytes, entry.player);
        PutScalar(bytes, entry.avatar);
        PutScalar(bytes, entry.epoch);
        PutScalar(bytes, static_cast<std::uint8_t>(entry.suspended));
    }
}

bool SessionRoster::Restore(std::string_view bytes) {
    std::size_t at = 0;
    if (bytes.size() < 4)
        return false;
    const auto count = GetScalar<std::uint32_t>(bytes, at);
    if (count > Net::kMaxSessionPlayers || bytes.size() != 4 + count * kEntryBytes)
        return false;
    SessionRoster next;
    std::uint64_t previous = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        Entry entry;
        entry.player = GetScalar<std::uint64_t>(bytes, at);
        entry.avatar = GetScalar<std::uint32_t>(bytes, at);
        entry.epoch = GetScalar<std::uint32_t>(bytes, at);
        const auto suspended = GetScalar<std::uint8_t>(bytes, at);
        if (entry.player <= previous || entry.avatar >= count || suspended > 1 ||
            !next.Adopt(entry.player, entry.avatar))
            return false;
        previous = entry.player;
        next.m_entries.back().epoch = entry.epoch;
        next.m_entries.back().suspended = suspended != 0;
    }
    *this = std::move(next);
    return true;
}

} // namespace Luminumbra::World
