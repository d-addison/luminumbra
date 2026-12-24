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
#include "../ecs/EntitySnapshot.h"
#include "../net/ReplicationProtocol.h"
#include "../net/SessionJoinProtocol.h"

#include <entt/entt.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::body {
class BodyRegistry;
struct BodyState;
struct BodyContinuation;
struct BodyStepResult;
} // namespace luminumbra::body
namespace Luminumbra::Systems {
class PhysicsSystem;
}
namespace Luminumbra::Replay {
struct BodyReplayBoot;
}

namespace Luminumbra::World {

struct PlayerAvatar {
    std::uint32_t player_id = 0;
    Vec3 position{0.0f}; // world-space ground anchor
    float facing = 0.0f; // yaw radians
    Vec3 velocity{0.0f}; // world units / second (kinematic until  physics)
};

// Internal continuation values, independent of the quantized diagnostic and wire
// projections. The payload uses little-endian scalar fields, never struct padding.
// Controller v1 (legacy Jolt) and v3 (isolated biped) both tag precision at bit 16.
// The physics payload is bounded to 64 KiB per owner (including contact caches).
struct PhysicsOwnerState {
    static constexpr std::size_t kMaxBytes = 65536;
    static constexpr std::uint32_t kLegacyControllerVersion = 1;
    static constexpr std::uint32_t kControllerVersion = 3;
    // Resolved in the physics translation unit with the Jolt build flags.
    static std::uint32_t ControllerVersion(bool biped);
    std::array<std::uint8_t, kMaxBytes> bytes{};
    std::uint32_t size = 0;
};

struct PlayerAvatarOwnerState {
    PlayerAvatar avatar{};
    PhysicsOwnerState physics{};
};

inline constexpr std::size_t kMaxAvatarOwnerBytes = PhysicsOwnerState::kMaxBytes + 40;
// Validates all three payload kinds without creating owners.
bool ValidatePhysicsOwner(const PhysicsOwnerState& state);
struct ControllerDescriptor {
    std::uint32_t kind = 0;
    std::uint32_t frozen_body = UINT32_MAX;
    bool biped = false;
};
bool DescribeController(const PhysicsOwnerState& state,
                        ControllerDescriptor& descriptor,
                        luminumbra::body::BodyContinuation* boundary = nullptr);
PlayerAvatar ProjectBodyAvatar(std::uint32_t player_id, const luminumbra::body::BodyState& state);
bool ValidateAvatarOwner(const PlayerAvatarOwnerState& state);
// Encoding and decoding leave every output unchanged on refusal. The outer
// version-1 header is 40 bytes, followed by exactly physics.size payload bytes.
bool EncodeAvatarOwner(const PlayerAvatarOwnerState& state,
                       std::span<std::uint8_t> output,
                       std::size_t& written);
bool DecodeAvatarOwner(std::span<const std::uint8_t> input, PlayerAvatarOwnerState& output);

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

// Position and facing for a SessionEvent. Decoding refuses anything but finite values.
std::vector<std::uint8_t> EncodeAvatarSpawn(const PlayerAvatar& avatar);
bool DecodeAvatarSpawn(std::span<const std::uint8_t> bytes, PlayerAvatar& avatar);

// Which session player controls which avatar. The host and every joined world apply the
// same tick records to it. player_id is the avatar's controller slot and changes when an
// earlier player departs. The session player id never changes and is never used again.
class SessionRoster {
public:
    static constexpr std::uint32_t kStateVersion = 1;
    static constexpr std::size_t kMaxStateBytes = 4 + Net::kMaxSessionPlayers * 17;
    struct Entry {
        std::uint64_t player = 0;
        std::uint32_t avatar = 0;
        std::uint32_t epoch = 0;
        bool suspended = false;
    };

    // Names the player of an avatar that exists already. Call it before the first tick.
    [[nodiscard]] bool Adopt(std::uint64_t player, std::uint32_t avatar);
    // Applies the events of one record between two ticks. Departures come first, so the
    // slots stay dense and a checkpoint can follow at any boundary. Refuses an event that
    // does not fit without changing anything. avatars must hold every controller.
    [[nodiscard]] bool Apply(const Net::SessionTickRecord& record,
                             std::vector<PlayerAvatar>& avatars,
                             Systems::PhysicsSystem& physics);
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
