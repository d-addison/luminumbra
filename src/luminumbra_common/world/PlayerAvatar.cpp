#include "PlayerAvatar.h"
#include "body/BodyStep.h"
#include "persistence/WorldSaveService.h"
#include "replay/BodyTickRecord.h"

#include "../components/CoreComponents.h"
#include "../core/DeterministicMath.h"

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

constexpr std::size_t kCharacterBytes = Net::kMaxCharacterBytes;
constexpr std::size_t kLegacySpawnBytes = 32;
constexpr std::size_t kSpawnBytes = kLegacySpawnBytes + kCharacterBytes;
constexpr std::size_t kLegacyEntryBytes = 29;
constexpr std::size_t kEntryBytes = kLegacyEntryBytes + kCharacterBytes;
static_assert(kSpawnBytes <= Net::kMaxSpawnBytes);
static_assert(SessionRoster::kMaxStateBytes == 4 + Net::kMaxSessionPlayers * kEntryBytes);

// The id, then zeros up to the fixed size.
template<typename Output>
void PutCharacter(Output& out, const std::string& id) {
    for (std::size_t i = 0; i < kCharacterBytes; ++i)
        out.push_back(static_cast<typename Output::value_type>(i < id.size() ? id[i] : '\0'));
}

// False for bytes that are not an id followed by zeros only.
template<typename Input>
bool GetCharacter(const Input& in, std::size_t& at, std::string& id) {
    id.clear();
    bool ended = false;
    for (std::size_t i = 0; i < kCharacterBytes; ++i) {
        const char c = static_cast<char>(in[at++]);
        if (c == '\0')
            ended = true;
        else if (ended)
            return false;
        else
            id.push_back(c);
    }
    return Net::ValidSessionCharacter(id);
}

// Session bodies are avatars. The kind is not stored.
bool IsSessionBody(const luminumbra::body::BodyKey& key) {
    return key.kind == luminumbra::body::BodyKind::Avatar && key.id != 0 && key.generation != 0;
}
} // namespace

std::vector<std::uint8_t> EncodeSessionSpawn(const SessionSpawn& spawn) {
    std::vector<std::uint8_t> bytes;
    for (const float value : {spawn.anchor.x, spawn.anchor.y, spawn.anchor.z})
        PutScalar(bytes, std::bit_cast<std::uint32_t>(value));
    PutScalar(bytes, spawn.body.id);
    PutScalar(bytes, spawn.body.generation);
    PutScalar(bytes, spawn.session_epoch);
    PutScalar(bytes, spawn.control_epoch);
    // A spawn without a race keeps the layout it always had; the race adds a fixed tail.
    if (!spawn.character.empty())
        PutCharacter(bytes, spawn.character);
    return bytes;
}

bool DecodeSessionSpawn(std::span<const std::uint8_t> bytes, SessionSpawn& spawn) {
    if (bytes.size() != kSpawnBytes && bytes.size() != kLegacySpawnBytes)
        return false;
    SessionSpawn next;
    std::size_t at = 0;
    for (float* value : {&next.anchor.x, &next.anchor.y, &next.anchor.z}) {
        *value = std::bit_cast<float>(GetScalar<std::uint32_t>(bytes, at));
        if (!std::isfinite(*value))
            return false;
    }
    next.body.kind = luminumbra::body::BodyKind::Avatar;
    next.body.id = GetScalar<std::uint64_t>(bytes, at);
    next.body.generation = GetScalar<std::uint32_t>(bytes, at);
    next.session_epoch = GetScalar<std::uint32_t>(bytes, at);
    next.control_epoch = GetScalar<std::uint32_t>(bytes, at);
    if (bytes.size() == kSpawnBytes && !GetCharacter(bytes, at, next.character))
        return false;
    if (!IsSessionBody(next.body) || next.session_epoch == 0 || next.control_epoch == 0)
        return false;
    spawn = next;
    return true;
}

luminumbra::body::BodyKey SessionBodyKey(std::uint64_t player) {
    return {luminumbra::body::BodyKind::Avatar, player, 1};
}

const SessionRoster::Entry* SessionRoster::Find(std::uint64_t player) const {
    const auto found = std::ranges::lower_bound(m_entries, player, {}, &Entry::player);
    return found != m_entries.end() && found->player == player ? &*found : nullptr;
}

bool SessionRoster::Adopt(std::uint64_t player,
                          std::uint32_t avatar,
                          const luminumbra::body::BodyKey& body,
                          std::string character) {
    if (player == 0 || Find(player) || m_entries.size() >= Net::kMaxSessionPlayers ||
        !IsSessionBody(body) || !Net::ValidSessionCharacter(character) ||
        std::ranges::any_of(m_entries, [&](const Entry& entry) {
            return entry.avatar == avatar || entry.body == body;
        }))
        return false;
    m_entries.insert(std::ranges::lower_bound(m_entries, player, {}, &Entry::player),
                     Entry{.player = player,
                                .avatar = avatar,
                                .body = body,
                                .character = std::move(character)});
    return true;
}

bool SessionRoster::Plan(const Net::SessionTickRecord& record,
                         luminumbra::body::BodyOwnerChange& change,
                         SessionRoster& next) const {
    using Kind = Net::SessionEventKind;
    luminumbra::body::BodyOwnerChange planned;
    auto entries = m_entries;
    std::vector<Entry> created;
    std::uint64_t previous = 0;
    for (const auto& event : record.events) {
        if (event.player <= previous)
            return false;
        previous = event.player;
        const auto entry = std::ranges::find(entries, event.player, &Entry::player);
        const bool known = entry != entries.end();
        switch (event.kind) {
            case Kind::Activate: {
                SessionSpawn spawn;
                // The key follows from the player. The host cannot hand out another body.
                if (known || !DecodeSessionSpawn(event.spawn, spawn) ||
                    spawn.body != SessionBodyKey(event.player) ||
                    spawn.session_epoch != event.epoch || spawn.control_epoch != 1)
                    return false;
                planned.added.push_back(
                    {.key = spawn.body, .anchor = spawn.anchor, .session_epoch = event.epoch});
                created.push_back({.player = event.player,
                                   .epoch = event.epoch,
                                   .body = spawn.body,
                                   .character = std::move(spawn.character)});
                continue;
            }
            case Kind::Suspend:
                if (!known || entry->suspended)
                    return false;
                entry->suspended = true;
                planned.resets.push_back({.key = entry->body});
                continue;
            case Kind::Resume:
                if (!known || !entry->suspended || event.epoch <= entry->epoch)
                    return false;
                entry->suspended = false;
                entry->epoch = event.epoch;
                planned.resets.push_back({.key = entry->body, .session_epoch = event.epoch});
                continue;
            case Kind::Depart:
                if (!known)
                    return false;
                planned.removed.push_back(entry->body);
                entries.erase(entry);
                continue;
        }
        return false;
    }
    if (entries.size() + created.size() > Net::kMaxSessionPlayers)
        return false;
    // Survivors keep their order. New avatars follow in player order.
    std::ranges::sort(entries, {}, &Entry::avatar);
    entries.insert(entries.end(), created.begin(), created.end());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        entries[i].avatar = static_cast<std::uint32_t>(i);
        planned.order.push_back(entries[i].body);
    }
    std::ranges::sort(entries, {}, &Entry::player);
    if (std::ranges::any_of(created, [&](const Entry& entry) {
            return std::ranges::count(entries, entry.body, &Entry::body) != 1;
        }))
        return false;
    change = std::move(planned);
    next.m_entries = std::move(entries);
    return true;
}

void SessionRoster::Capture(std::string& bytes) const {
    bytes.clear();
    PutScalar(bytes, static_cast<std::uint32_t>(m_entries.size()));
    // Without any race the roster keeps its old layout and so its old bytes.
    const bool with_character = std::any_of(m_entries.begin(), m_entries.end(),
                                            [](const Entry& e) { return !e.character.empty(); });
    for (const auto& entry : m_entries) {
        PutScalar(bytes, entry.player);
        PutScalar(bytes, entry.avatar);
        PutScalar(bytes, entry.epoch);
        PutScalar(bytes, static_cast<std::uint8_t>(entry.suspended));
        PutScalar(bytes, entry.body.id);
        PutScalar(bytes, entry.body.generation);
        if (with_character)
            PutCharacter(bytes, entry.character);
    }
}

bool SessionRoster::Restore(std::string_view bytes) {
    std::size_t at = 0;
    if (bytes.size() < 4)
        return false;
    const auto count = GetScalar<std::uint32_t>(bytes, at);
    // A roster from before characters has none.
    const bool legacy = bytes.size() == 4 + std::size_t{count} * kLegacyEntryBytes;
    if (count > Net::kMaxSessionPlayers ||
        (!legacy && bytes.size() != 4 + std::size_t{count} * kEntryBytes))
        return false;
    SessionRoster next;
    std::uint64_t previous = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        Entry entry;
        entry.player = GetScalar<std::uint64_t>(bytes, at);
        entry.avatar = GetScalar<std::uint32_t>(bytes, at);
        entry.epoch = GetScalar<std::uint32_t>(bytes, at);
        const auto suspended = GetScalar<std::uint8_t>(bytes, at);
        entry.body.kind = luminumbra::body::BodyKind::Avatar;
        entry.body.id = GetScalar<std::uint64_t>(bytes, at);
        entry.body.generation = GetScalar<std::uint32_t>(bytes, at);
        if (!legacy && !GetCharacter(bytes, at, entry.character))
            return false;
        if (entry.player <= previous || entry.avatar >= count || suspended > 1 ||
            !next.Adopt(entry.player, entry.avatar, entry.body, std::move(entry.character)))
            return false;
        previous = entry.player;
        next.m_entries.back().epoch = entry.epoch;
        next.m_entries.back().suspended = suspended != 0;
    }
    *this = std::move(next);
    return true;
}

} // namespace Luminumbra::World
