#pragma once

// What a player of a joinable session does to the world beyond moving its body: digging,
// farming, carrying and striking. An action travels in the player's input, so every world
// decides about it at the same tick, from the same state, with the same answer. The answer
// stays in the state, where the player that asked can read it.

#include "../../../include/luminumbra/core/Types.h"
#include "GroundObjectStore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace Luminumbra::world {

// The pause after any action of a player, answered or refused. Making and mending take longer.
inline constexpr std::uint64_t kSessionActionTicks = 6;

enum class SessionActionKind : std::uint8_t {
    Dig = 1,
    Fill = 2,
    Plant = 3, // subject: the 16-bit id of the species
    Water = 4,
    Fertilize = 5,
    Harvest = 6,
    PickUp = 7,
    Throw = 8,     // the carried item in the hand flies towards the aim
    Equip = 9,     // subject: the place of the carried item, from 0
    Strike = 10,   // no longer does anything: a swing is body input
    TendFire = 11, // aim: the hearth; subject: its id, the HearthAction times 256, for Give the
                   // place times 65536
    Eat = 12,      // the item in the hand
    // Aim: the container; subject: ContainerSubject of world/WorldContainers.h.
    OpenContainer = 13,
    CloseContainer = 14,
    TakeOut = 15, // one item, into the hand
    PutIn = 16,   // the held item
    // The same, between the container and the pack: as many of one place as fit.
    TakeToPack = 17,
    PutFromPack = 18,
    TakeAll = 19,
    // Subject: PackSubject of world/BodyPacks.h.
    StowInPack = 20, // the held item
    HoldFromPack = 21,
    ArrangePack = 22,
    EatFromPack = 23,
    // Subject: a DeathCost of world/BodyHealth.h.
    ChooseDeathCost = 24,
    // Subject: 1 while the player looks through a free camera, 0 after it.
    Watch = 25,
    // Subject: PackSubject of world/BodyPacks.h. No aim; the player works with what the pack holds.
    MakeItem = 32,   // item: the recipe of the making table, counted from 0
    RepairItem = 33, // slot: the worn tool
};

struct SessionAction {
    std::uint32_t sequence = 0; // ascends per player, from 1
    SessionActionKind kind{};
    std::array<std::int32_t, 3> aim_mm{};
    std::uint32_t subject = 0;
    bool operator==(const SessionAction&) const = default;
};

enum class SessionActionResult : std::uint8_t {
    Done = 0,
    TooFar = 1,
    TooSoon = 2,
    Unavailable = 3,  // the ground there cannot be changed now
    Occupied = 4,     // somebody stands there
    NothingThere = 5, // no plant, item or player at the aim
    HandsFull = 6,
    NothingHeld = 7,
    NoSeeds = 8,
    NotRipe = 9,
    Unsupported = 10, // malformed, or something this world does not know
    TooHeavy = 11,
    Taken = 12,       // another player holds it
    NotFood = 13,     // the item in the hand
    NotOpen = 14,     // the container
    NoRoom = 15,      // in the container or the pack
    NotAccepted = 16, // the container or the pack does not take such an item
    NotHungry = 17,
    Spoiled = 18,
    Down = 19, // the player is dead for now
    // Making and repairing, see game/PackMaking.h. Far from the numbers that other work uses.
    Missing = 30,   // a thing that the recipe or the repair needs is not in the pack
    NeedsTool = 31, // no tool of the kind that the recipe names
    NeedsFire = 32, // the recipe is made at a fire and none burns within reach
    Whole = 33,     // the tool needs no repair
};

[[nodiscard]] constexpr bool KnownSessionResult(std::uint8_t result) {
    return result <= static_cast<std::uint8_t>(SessionActionResult::Down) ||
           (result >= static_cast<std::uint8_t>(SessionActionResult::Missing) &&
            result <= static_cast<std::uint8_t>(SessionActionResult::Whole));
}

inline constexpr std::size_t kSessionActionBytes = 21;
inline constexpr std::size_t kSessionCarriedItems = 4;
inline constexpr float kSessionDigRadius = 3.0f;
// From the standing eye to the aim, in metres. They leave room for a player that sees its own
// body ahead of the host, or crouches.
inline constexpr float kSessionTerrainReach = 7.0f;
inline constexpr float kSessionFarmReach = 6.0f;
inline constexpr float kSessionPickUpReach = 4.0f;
inline constexpr float kSessionThrowReach = 9.0f;
inline constexpr float kSessionStrikeReach = 3.5f;
inline constexpr float kSessionFireReach = 4.0f;
inline constexpr float kSessionContainerReach = 4.0f;

[[nodiscard]] bool KnownSessionAction(std::uint8_t kind);
[[nodiscard]] float SessionActionReach(SessionActionKind kind);
// Coordinates outside of the world give nothing.
[[nodiscard]] std::optional<std::array<std::int32_t, 3>> SessionActionAim(const Vec3& position);
[[nodiscard]] std::array<std::uint8_t, kSessionActionBytes>
EncodeSessionAction(const SessionAction& action);
[[nodiscard]] bool DecodeSessionAction(std::span<const std::uint8_t> bytes, SessionAction& action);

// Something that a player did to the world, for the eyes and ears of everybody near. Every
// world of a session decides the actions itself, so this never travels.
struct SessionDeed {
    std::uint64_t tick = 0;
    std::uint64_t player = 0;
    SessionActionKind kind{};
    bool landed = false; // an earlier throw came down
    std::array<std::int32_t, 3> at_mm{};
    std::uint32_t subject = 0; // that of the action
    std::uint64_t item = 0;    // the ground object, or 0
    std::uint32_t item_type = 0;
    bool operator==(const SessionDeed&) const = default;
};

// An item that a player has thrown and that has not come down yet.
struct ThrownItem {
    GroundObject item; // its position is the middle of the item
    std::uint64_t player = 0;
    std::array<std::int32_t, 3> velocity_mm_s{};
    std::uint16_t ticks = 0; // in the air
    bool operator==(const ThrownItem&) const = default;
};

// What a player carries, and how its last action ended.
struct SessionHands {
    std::uint32_t last_sequence = 0;
    SessionActionKind last_kind{}; // 0 before the first action
    SessionActionResult last_result = SessionActionResult::Done;
    std::uint64_t ready_tick = 0; // no action before this tick
    std::uint16_t seeds = 5;
    std::uint16_t harvests = 0;
    std::uint8_t in_hand = 0;
    std::array<std::optional<GroundObject>, kSessionCarriedItems> items{};
    bool operator==(const SessionHands&) const = default;
};

} // namespace Luminumbra::world
