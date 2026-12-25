#pragma once

// Server-authoritative player avatar: engine-generic
// sim state for one connected player. A stable per-player id + a kinematic
// transform. The authoritative dedicated server
// owns the avatar list; avatar positions feed the multi-anchor chunk-streaming
// vector (each player streams their own near surface), and the avatars fold
// DETERMINISTICALLY into the ECS entity snapshot / `entities` sub-hash.
//
// Avatars use deterministic spawn layout and snapshot projection. Network
// connections drive their per-tick input and the server owns collision.
//
// DETERMINISM: the spawn layout is a PURE function of player_id (no RNG, no
// wall-clock). The snapshot quantizes positions to fixed-point millimetres so the
// `entities` sub-hash is robust to float formatting and bit-reproducible run to
// run. RENDER/sim one-way: avatars are NOT in the top-level world_hash
// composition (chunk+wind+weather+aether) — they populate the separate `entities`
// desync sub-hash, which is empty (byte-identical to the headless lane)
// whenever no avatars are present.

#include "../../../include/luminumbra/core/Types.h"
#include "../body/BodyOwners.h"
#include "../ecs/EntitySnapshot.h"
#include "../net/ReplicationProtocol.h"
#include "../net/SessionJoinProtocol.h"
#include "CharacterOwner.h"

#include <entt/entt.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::body {
struct BodyStepResult;
} // namespace luminumbra::body
namespace Luminumbra::Replay {
struct BodyReplayBoot;
}

namespace Luminumbra::World {

// Deterministic spawn OFFSET (world XZ, Y left 0) for player N, as a phyllotaxis
// (sunflower) ring around the world spawn so N players fan out reproducibly and
// without overlap. PURE function of player_id. The caller adds the world spawn
// and terrain-clamps Y. player_id 0 -> the spawn point itself (zero offset).
Vec3 DeterministicAvatarSpawnOffset(std::uint32_t player_id);

// Projects a set of avatars into the canonical ECS entity snapshot (one record
// per avatar, entity_id = player_id, a single "PlayerAvatar" component carrying
// the quantized transform). Ordered by the snapshot contract (entity_id
// ascending). An EMPTY avatar list yields an EMPTY snapshot — byte-identical to
// the zero-avatar headless lane, so the default world_hash/entities sub-hash is
// unchanged when no players are connected.
Ecs::EntityRegistrySnapshot BuildAvatarEntitySnapshot(const std::vector<PlayerAvatar>& avatars);

// The entity checksum consumes this byte string directly. Empty body rosters
// preserve the exact legacy avatar JSON, including the empty projection.
std::string BuildSessionEntityProjection(const std::vector<PlayerAvatar>& avatars,
                                         const luminumbra::body::BodyRegistry& roster,
                                         const luminumbra::body::BodyStepResult& step,
                                         const Replay::BodyReplayBoot* boot);

// Project avatars into the network replication entity set the
// authoritative server broadcasts (ReplicationServer::BroadcastSnapshot). Each
// avatar becomes one ReplEntityState (entity_id = player_id; position quantized
// to mm, facing to milli-radians; flags bit0 = grounded). This is the bridge
// from the SIM avatar list to the WIRE form -- the same positions that feed the
// streaming anchors + the entities sub-hash, now sent to clients.
std::vector<Net::ReplEntityState> BuildAvatarReplStates(const std::vector<PlayerAvatar>& avatars);

// General ECS-to-wire bridge. Projects every entity carrying a
// TransformComponent + Components::ReplicatedComponent into a ReplEntityState
// (entity_id = network_id; position quantized; yaw derived from the transform
// rotation; type_id/anim_state/anim_phase/flags from the ReplicatedComponent).
// This is what server-spawned NPCs / animals / projectiles use to replicate --
// the same machinery as avatars, now driven off the registry by type. Ordered by
// network_id for a stable snapshot.
std::vector<Net::ReplEntityState> BuildEntityReplStates(const entt::registry& registry);

// The spawn data of an Activate event: which body a new player gets, where it stands and
// with which input epochs it starts.
struct SessionSpawn {
    luminumbra::body::BodyKey body;
    Vec3 anchor{0.0f}; // standing eye height
    std::uint32_t session_epoch = 1;
    std::uint32_t control_epoch = 1;
    // The character the player begins as, see Net::kMaxCharacterBytes. Empty is the default.
    // The host has already checked it against what the game knows. This layer only keeps it.
    std::string character = {};
};
std::vector<std::uint8_t> EncodeSessionSpawn(const SessionSpawn& spawn);
// Refuses positions that are not finite, and a key or epoch that no body can have.
bool DecodeSessionSpawn(std::span<const std::uint8_t> bytes, SessionSpawn& spawn);

// The body that a player gets when it joins. Player ids are never used again.
luminumbra::body::BodyKey SessionBodyKey(std::uint64_t player);

// Which session player controls which avatar and body. The host and every joined world
// apply the same tick records to it. The avatar index is a place in the avatar list and
// changes when an earlier player departs. The player id and the body key never change, so a
// player that returns finds its own body.
class SessionRoster {
public:
    static constexpr std::uint32_t kStateVersion = 2;
    static constexpr std::size_t kMaxStateBytes = 4 + Net::kMaxSessionPlayers * 45;
    struct Entry {
        std::uint64_t player = 0;
        std::uint32_t avatar = 0;
        std::uint32_t epoch = 0;
        bool suspended = false;
        luminumbra::body::BodyKey body;
        // The character of the player, see SessionSpawn. It stays with the player for good.
        std::string character = {};
    };

    // Names the player of an avatar that exists already. Call it before the first tick.
    [[nodiscard]] bool Adopt(std::uint64_t player,
                             std::uint32_t avatar,
                             const luminumbra::body::BodyKey& body,
                             std::string character = {});
    // Works out what the events of one record mean: the bodies to change and the roster that
    // is right once they have changed. The avatar indices stay dense and the surviving ones
    // keep their order. Refuses an event that does not fit. Changes nothing itself.
    [[nodiscard]] bool Plan(const Net::SessionTickRecord& record,
                            luminumbra::body::BodyOwnerChange& change,
                            SessionRoster& next) const;
    [[nodiscard]] const Entry* Find(std::uint64_t player) const;
    [[nodiscard]] const std::vector<Entry>& entries() const {
        return m_entries;
    }

    // Canonical bytes for a SessionModuleState. Restore refuses invalid input unchanged.
    void Capture(std::string& bytes) const;
    [[nodiscard]] bool Restore(std::string_view bytes);

private:
    // Ascending by player.
    std::vector<Entry> m_entries;
};

} // namespace Luminumbra::World
