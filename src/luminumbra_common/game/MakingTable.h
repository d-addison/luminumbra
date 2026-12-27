#pragma once

// What hands and fire can make out of what a player carries, and how much a repair gives.
// Data (data/common/items/making.json), read with the item catalogue and covered by its digest,
// so a host and its visitors make the same things from the same things.
//
// The table knows no pack, no fire and no clock. game/PackMaking.h applies it.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::game {
class ItemCatalogue;

enum class MakePlace : std::uint8_t {
    Hand, // anywhere
    Fire  // a fire burns within reach
};

// How much of one item, by the name that stacks and containers use.
struct MakeAmount {
    std::string item_id;
    std::uint32_t count = 0;
};

struct MakeRecipe {
    std::string id;
    MakePlace place = MakePlace::Hand;
    // 1 primitive, 2 jerry-rigged, 3 old technology. Each level is a new principle.
    std::uint8_t level = 1;
    std::vector<MakeAmount> inputs; // all used up
    MakeAmount output;
    std::uint32_t ticks = 0; // the player is busy this long afterwards
    std::string tool;        // optional tool_action of a tool in the pack; it wears, never used up
};

class MakingTable {
public:
    static constexpr const char* kSchema = "luminumbra.game.making.v1";
    static constexpr const char* kRelativePath = "data/common/items/making.json";
    static constexpr std::size_t kMaxRecipes = 64;
    static constexpr std::size_t kMaxInputs = 6;
    static constexpr std::uint32_t kMaxCount = 99;
    static constexpr std::uint32_t kMaxTicks = 1800; // one minute at 30 Hz

    // Strict: refuses an unknown item, an input that is food or a tool, an output that is not
    // an item, a tool name that no tool of the catalogue has, a repair that gives nothing and
    // two recipes of one name. A failure leaves `out` unchanged.
    static bool
    parse(std::string_view bytes, const ItemCatalogue& items, MakingTable& out, std::string& error);

    [[nodiscard]] std::span<const MakeRecipe> Recipes() const {
        return m_recipes;
    }
    // Null for a number that is no recipe.
    [[nodiscard]] const MakeRecipe* Find(std::size_t index) const {
        return index < m_recipes.size() ? &m_recipes[index] : nullptr;
    }
    // Condition points that one unit of a tool's repair material gives back.
    [[nodiscard]] std::uint32_t RepairGain() const {
        return m_repair_gain;
    }
    [[nodiscard]] std::uint32_t RepairTicks() const {
        return m_repair_ticks;
    }

private:
    std::vector<MakeRecipe> m_recipes;
    std::uint32_t m_repair_gain = 0;
    std::uint32_t m_repair_ticks = 0;
};

} // namespace luminumbra::game
