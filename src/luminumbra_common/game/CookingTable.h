#pragma once

// What a fire does to things: which items are fuel, which places hold food over the heat and
// what each dish becomes. Data (data/common/items/cooking.json), read with the item catalogue
// and covered by its digest, so a host and its visitors cook alike.
//
// The table knows no fire. A heat source brings heat units per tick (1000 is a full flame),
// a place holds up to kCookInputs items, and a recipe says how many units turn those items
// into a dish and how many more burn it. Any source of heat can use it the same way.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::game {
class ItemCatalogue;

inline constexpr std::size_t kCookPlaces = 3; // places that one heat source offers
inline constexpr std::size_t kCookInputs = 4; // items on one place
// One second at the canonical 30 Hz under a full flame.
inline constexpr std::uint32_t kHeatUnitsPerSecond = 30'000;
// No dish needs more than this to cook and to burn together, so progress fits 32 bits.
inline constexpr std::uint32_t kMaxCookSeconds = 3600;
inline constexpr std::uint32_t kMaxCookProgress = 2 * kMaxCookSeconds * kHeatUnitsPerSecond;

enum class CookHeat : std::uint8_t {
    Flames, // only while there are flames, such as over a spit
    Any     // flames and embers, such as a bed of embers
};

struct CookHolder {
    std::string id;
    std::uint32_t slots = 1; // 1..kCookInputs
    CookHeat heat = CookHeat::Flames;
};

struct CookFuel {
    std::uint32_t item = 0; // the item type
    std::uint32_t fuel = 0; // in fuel bed units, see FuelBedTuning::log_fuel
};

struct CookRecipe {
    std::string id;
    std::uint32_t holder = 0;          // index into the holders
    std::vector<std::uint32_t> inputs; // item types, ascending, repeated for two of a kind
    std::uint32_t output = 0;          // item type of the dish
    std::uint32_t burnt = 0;           // item type of what is left when it burns
    std::uint32_t cook_units = 0;      // heat until it is done
    std::uint32_t burn_units = 0;      // more heat until it is burnt
};

enum class CookStage : std::uint8_t {
    Raw,
    Done,
    Burnt
};

class CookingTable {
public:
    static constexpr const char* kSchema = "luminumbra.game.cooking.v1";
    static constexpr const char* kRelativePath = "data/common/items/cooking.json";
    static constexpr std::size_t kMaxFuels = 16;
    static constexpr std::size_t kMaxRecipes = 64;

    // Strict: refuses an unknown item, a food that is not raw, a dish that is neither cooked nor
    // dried, a burnt thing that is not burnt, a fuel that is food or a tool, a place without room
    // for its recipe, two recipes for the same things on one place and a fuel that no log of the
    // fuel bed can be. A failure leaves `out` unchanged.
    static bool parse(std::string_view bytes,
                      const ItemCatalogue& items,
                      CookingTable& out,
                      std::string& error);

    [[nodiscard]] std::span<const CookHolder> Holders() const {
        return m_holders;
    }
    [[nodiscard]] std::span<const CookRecipe> Recipes() const {
        return m_recipes;
    }
    [[nodiscard]] std::span<const CookFuel> Fuels() const {
        return m_fuels;
    }
    // The fuel units of an item, or zero when it is not fuel.
    [[nodiscard]] std::uint32_t FuelOf(std::uint32_t type) const;
    // The recipe that exactly these things make on a holder, in any order.
    [[nodiscard]] const CookRecipe* Complete(std::size_t holder,
                                             std::span<const std::uint32_t> types) const;
    // True when these things can still become part of a recipe of the holder.
    [[nodiscard]] bool Fits(std::size_t holder, std::span<const std::uint32_t> types) const;
    // Raw until `cook_units`, done until `cook_units + burn_units`, then burnt.
    [[nodiscard]] static CookStage StageOf(const CookRecipe& recipe, std::uint32_t progress);

private:
    std::vector<CookHolder> m_holders;
    std::vector<CookFuel> m_fuels;
    std::vector<CookRecipe> m_recipes;
};

} // namespace luminumbra::game
