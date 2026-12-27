#pragma once

// Making, wearing and repairing on what a player carries. Pure rules over an item store and the
// making table: no session, no clock but the tick that the caller gives, no fire but the fact
// that the caller tells. The pack module (world/BodyPacks.h) calls them, so a player alone in
// a world and a visitor of a host make, wear and repair the same way.
//
// Every verb works on a copy and changes the store only when it succeeds: a refusal, also a
// full pack, loses nothing.

#include "../containers/ContainerTypes.h"
#include "MakingTable.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace luminumbra::game {
class ItemCatalogue;

enum class MakeRefusal : std::uint8_t {
    None,
    Missing,   // an input is not there in the number that the recipe uses up
    NeedsTool, // the tool of the recipe is not in the store
    NeedsFire, // a recipe of the fire, and none burns within reach
    NoRoom     // the output does not fit once the inputs are gone
};

enum class RepairRefusal : std::uint8_t {
    None,
    NothingThere, // the place is empty
    NotATool,     // not a tool, or a tool that has no repair material
    Whole,        // the tool is in full condition
    Missing       // none of the repair material is in the store
};

// Uses up exactly the inputs, wears the tool of the recipe once and adds exactly the output,
// dated `tick`. `fire_near` is true while a fire burns within reach.
[[nodiscard]] MakeRefusal Make(const ItemCatalogue& items,
                               const MakeRecipe& recipe,
                               bool fire_near,
                               std::uint64_t tick,
                               Luminumbra::Containers::ItemStore& store);

// One unit of the repair material of the tool in `slot` is used up and the tool gains
// `gain` condition points, to 100 at most. The tool is never removed.
[[nodiscard]] RepairRefusal Repair(const ItemCatalogue& items,
                                   std::uint32_t gain,
                                   std::size_t slot,
                                   Luminumbra::Containers::ItemStore& store);

// The place of the tool of this action in the best condition, the first of equals.
[[nodiscard]] std::optional<std::size_t> FindTool(const ItemCatalogue& items,
                                                  const Luminumbra::Containers::ItemStore& store,
                                                  std::string_view action);

// Ticks that a job takes with a tool: `hand_ticks` with bare hands, half of that with a tool
// in full condition, and the same as bare hands with a tool that is worn out.
[[nodiscard]] std::uint32_t WorkTicksWithTool(std::uint32_t hand_ticks, std::uint32_t condition);

} // namespace luminumbra::game
