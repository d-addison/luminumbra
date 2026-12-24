#pragma once

// Durable body continuation of a persistent creature.
//
// A creature without CreatureBodyComponent is the existing Jolt or coarse creature,
// and every hash and save byte stays as it was. The component is the opt-in. Nothing
// in the session adds it until the common body path is activated for creatures.

#include "body/BodyRegistry.h"
#include "body/BodyResources.h"
#include "body/BodyState.h"
#include "body/BodySweep.h"

#include <entt/entity/fwd.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::ai {

inline constexpr std::uint32_t kCreatureBodyVersion = 1;
// One record: the canonical state block plus shapes, impulses and tier data.
inline constexpr std::size_t kMaxCreatureBodyRecordBytes = 8192;
inline constexpr std::size_t kMaxCreatureImpulses = 16;
// A linked group moves between tiers as one unit, so it must fit the owner budget.
inline constexpr std::size_t kMaxCreatureGroup = 64;

enum class CreatureBodyTier : std::uint8_t {
    Full = 0,
    Coarse = 1,
    Suspended = 2
};

// Why a body belongs to its parent's group.
enum class CreatureLink : std::uint8_t {
    None = 0,
    Carried = 1,
    Seat = 2,
    Possession = 3
};

struct CreatureBodyComponent {
    // state.tick is the last tick this body spent, in any tier.
    body::BodyState state;
    std::string profile_digest;
    body::SweepShapeSet shapes;
    std::vector<body::BodyImpulse> pending;
    body::BodyLoad load{};
    CreatureBodyTier tier = CreatureBodyTier::Full;
    // Consecutive eligible ticks spent beyond the leave distance.
    std::uint16_t outside_ticks = 0;
    CreatureLink link = CreatureLink::None;
    body::BodyKey parent;
    // The certified route in progress. Zero means none.
    std::uint64_t route_digest = 0;
    std::uint32_t route_cursor = 0;

    friend bool operator==(const CreatureBodyComponent& a, const CreatureBodyComponent& b);
};

// Little-endian, versioned and digest-framed. Both leave the output alone on refusal.
[[nodiscard]] bool EncodeCreatureBody(const CreatureBodyComponent& record, std::string& output);
[[nodiscard]] bool DecodeCreatureBody(std::string_view bytes, CreatureBodyComponent& output);

// The JSON form: lowercase hexadecimal text cut into full blocks and one last block.
inline constexpr std::size_t kCreatureBodyBlockChars = 1024;
inline constexpr std::size_t kMaxCreatureBodyBlocks =
    2 * kMaxCreatureBodyRecordBytes / kCreatureBodyBlockChars;
// Budgets of the saved text, separate from the version 1 controller allowance. Only a
// Body member that is present earns credit: its key, two objects, three field keys, the
// version, the block array and the blocks, plus quotes and commas around them.
inline constexpr std::size_t kCreatureBodyNodes = 8 + kMaxCreatureBodyBlocks;
inline constexpr std::size_t kMaxCreatureBodyTextBytes = 2 * kMaxCreatureBodyRecordBytes + 128;
inline constexpr std::size_t kMaxCreatureBodyTotalBytes = std::size_t{64} * 1024 * 1024;
[[nodiscard]] std::vector<std::string> CreatureBodyBlocks(std::string_view bytes);
[[nodiscard]] bool CreatureBodyBytes(std::span<const std::string> blocks, std::string& output);

// The same floor that the coarse tier uses, and the value the game reads back.
[[nodiscard]] std::int64_t CreatureMillimetres(float metres);
[[nodiscard]] float CreatureHorizontalMetres(std::int64_t mm);

// Compares a body with the creature components that describe the same animal. Returns
// nullptr when they agree. Participation comes from the Controller component alone.
[[nodiscard]] const char* CreatureBodyConflict(const entt::registry& registry, entt::entity entity);

// Resolves parents and impulse sources after every record is known. `owners` names
// valid keys outside the creature store. Returns nullptr when the graph is sound.
[[nodiscard]] const char*
CreatureBodyGraphConflict(std::span<const CreatureBodyComponent* const> records,
                          std::span<const body::BodyKey> owners = {});

struct CreatureBodySeed {
    std::string profile_digest;
    body::SweepShapeSet shapes;
    // The support of a grounded creature. Ignored in the air.
    body::SupportFrame support;
    // Facing in body units, about the profile's forward axis.
    std::int32_t yaw = 0;
    std::uint32_t generation = 0;
    std::uint64_t tick = 0;
};
// Gives a participating creature its first body from its existing components, rounding
// the position once. A creature that does not participate is refused, never enrolled.
[[nodiscard]] bool AdoptCreatureBody(entt::registry& registry,
                                     entt::entity entity,
                                     const CreatureBodySeed& seed,
                                     std::string& error);

} // namespace luminumbra::ai
