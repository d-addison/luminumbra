#pragma once

// Kinematic character owners: the values physics captures and restores for one
// controlled character. Spawn layout, entity projection and replication policy
// belong to the composed game (PlayerAvatar.h).

#include "../../../include/luminumbra/core/Types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace luminumbra::body {
struct BodyState;
struct BodyContinuation;
} // namespace luminumbra::body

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

} // namespace Luminumbra::World
