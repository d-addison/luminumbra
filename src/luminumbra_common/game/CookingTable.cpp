#include "CookingTable.h"

#include "../systems/FuelBedSystem.h"
#include "ItemCatalogue.h"
#include "StrictItemJson.h"
#include "core/JsonCompare.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace luminumbra::game {
namespace {
using Json = nlohmann::json;

void Require(bool ok, const std::string& reason) {
    if (!ok)
        throw std::invalid_argument(reason);
}

bool IdValid(const Json& value) {
    if (!value.is_string())
        return false;
    const auto& id = value.get_ref<const std::string&>();
    return !id.empty() && id.size() <= 64 && std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

std::uint32_t Number(const Json& value, std::uint32_t least, std::uint32_t most, const char* what) {
    Require(value.is_number_unsigned() && value.get<std::uint64_t>() >= least &&
                value.get<std::uint64_t>() <= most,
            std::string(what) + " must be a whole number in " + std::to_string(least) + ".." +
                std::to_string(most));
    return value.get<std::uint32_t>();
}

const Json& Member(const Json& object, const char* key) {
    Require(object.is_object() && object.contains(key), std::string("missing ") + key);
    return object.at(key);
}

const ItemDefinition& Item(const ItemCatalogue& items, const Json& name, const char* what) {
    Require(name.is_string(), std::string(what) + " must name an item");
    const auto* item = items.FindByName(name.get_ref<const std::string&>());
    Require(item != nullptr, std::string(what) + " names an unknown item");
    return *item;
}

// Food of this kind that nothing else about the item changes.
const ItemDefinition&
FoodIn(const ItemCatalogue& items, const Json& name, FoodState state, const char* what) {
    const auto& item = Item(items, name, what);
    Require(item.kind == ItemKind::Food && item.food_state == state && item.payload == 0,
            std::string(what) + " is not food in the state that the recipe needs");
    return item;
}

bool Includes(std::span<const std::uint32_t> whole, std::span<const std::uint32_t> part) {
    // Both ascending.
    return std::ranges::includes(whole, part);
}

} // namespace

bool CookingTable::parse(std::string_view bytes,
                         const ItemCatalogue& items,
                         CookingTable& out,
                         std::string& error) {
    try {
        Require(!bytes.empty() && bytes.size() <= ItemCatalogue::kMaxBytes, "empty or oversized");
        const auto document = detail::ParseUniqueKeys(bytes);
        Require(document.is_object() && document.size() == 4 &&
                    Luminumbra::Core::JsonEquals(Member(document, "schema"), kSchema),
                "invalid root or schema");
        CookingTable table;

        const auto& fuels = Member(document, "fuels");
        Require(fuels.is_array() && fuels.size() <= kMaxFuels, "invalid fuels");
        const std::uint32_t most_fuel = luminumbra::sim::FuelBedTuning{}.log_fuel;
        for (const auto& row : fuels) {
            Require(row.is_object() && row.size() == 2, "invalid fuel keys");
            const auto& item = Item(items, Member(row, "item"), "fuel");
            Require(item.kind == ItemKind::Plain && item.payload == 0, "fuel must be a plain item");
            const auto seconds =
                Number(Member(row, "burn_seconds"), 1, kMaxCookSeconds, "burn_seconds");
            const std::uint64_t fuel = std::uint64_t{seconds} * kHeatUnitsPerSecond;
            Require(fuel <= most_fuel, "a log of the fuel bed cannot hold " + item.id);
            Require(table.FuelOf(item.type) == 0, "fuel named twice: " + item.id);
            table.m_fuels.push_back({item.type, static_cast<std::uint32_t>(fuel)});
        }

        const auto& holders = Member(document, "holders");
        Require(holders.is_array() && !holders.empty() && holders.size() <= kCookPlaces,
                "invalid holders");
        for (const auto& row : holders) {
            Require(row.is_object() && row.size() == 3 && IdValid(Member(row, "id")),
                    "invalid holder keys");
            CookHolder holder;
            holder.id = row.at("id").get<std::string>();
            Require(std::ranges::none_of(
                        table.m_holders,
                        [&](const CookHolder& other) { return other.id == holder.id; }),
                    "holder named twice: " + holder.id);
            holder.slots = Number(Member(row, "slots"), 1, kCookInputs, "slots");
            const auto& heat = Member(row, "heat");
            Require(heat.is_string() && (heat == "flames" || heat == "any"),
                    "heat must be flames or any");
            holder.heat = heat == "any" ? CookHeat::Any : CookHeat::Flames;
            table.m_holders.push_back(std::move(holder));
        }

        const auto& recipes = Member(document, "recipes");
        Require(recipes.is_array() && !recipes.empty() && recipes.size() <= kMaxRecipes,
                "invalid recipes");
        for (const auto& row : recipes) {
            Require(row.is_object() && row.size() == 7 && IdValid(Member(row, "id")),
                    "invalid recipe keys");
            CookRecipe recipe;
            recipe.id = row.at("id").get<std::string>();
            Require(std::ranges::none_of(
                        table.m_recipes,
                        [&](const CookRecipe& other) { return other.id == recipe.id; }),
                    "recipe named twice: " + recipe.id);
            // The holder is named; it sits at its place in the file.
            const auto& holder_name = Member(row, "holder");
            Require(holder_name.is_string(), "holder must be a name");
            const auto holder = std::ranges::find(
                table.m_holders, holder_name.get_ref<const std::string&>(), &CookHolder::id);
            Require(holder != table.m_holders.end(), "recipe " + recipe.id + " names no holder");
            recipe.holder = static_cast<std::uint32_t>(holder - table.m_holders.begin());
            const auto& inputs = Member(row, "inputs");
            Require(inputs.is_array() && !inputs.empty() && inputs.size() <= holder->slots,
                    "recipe " + recipe.id + " has more inputs than " + holder->id + " holds");
            for (const auto& name : inputs)
                recipe.inputs.push_back(FoodIn(items, name, FoodState::Raw, "input").type);
            std::ranges::sort(recipe.inputs);
            // A dish is cooked, or dried when the heat takes the water out and keeps the food.
            const auto& dish = Item(items, Member(row, "output"), "output");
            const auto& output =
                FoodIn(items,
                       Member(row, "output"),
                       dish.food_state == FoodState::Dried ? FoodState::Dried : FoodState::Cooked,
                       "output");
            const auto& burnt = FoodIn(items, Member(row, "burnt"), FoodState::Burnt, "burnt");
            recipe.output = output.type;
            recipe.burnt = burnt.type;
            const auto cook =
                Number(Member(row, "cook_seconds"), 1, kMaxCookSeconds, "cook_seconds");
            const auto burn =
                Number(Member(row, "burn_seconds"), 1, kMaxCookSeconds, "burn_seconds");
            recipe.cook_units = cook * kHeatUnitsPerSecond;
            recipe.burn_units = burn * kHeatUnitsPerSecond;
            Require(table.Complete(recipe.holder, recipe.inputs) == nullptr,
                    "two recipes make something of the same things on " + holder->id);
            table.m_recipes.push_back(std::move(recipe));
        }
        out = std::move(table);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Cooking table: ") + exception.what();
        return false;
    }
}

std::uint32_t CookingTable::FuelOf(std::uint32_t type) const {
    const auto found = std::ranges::find(m_fuels, type, &CookFuel::item);
    return found == m_fuels.end() ? 0 : found->fuel;
}

const CookRecipe* CookingTable::Complete(std::size_t holder,
                                         std::span<const std::uint32_t> types) const {
    if (types.empty() || types.size() > kCookInputs)
        return nullptr;
    std::array<std::uint32_t, kCookInputs> sorted{};
    std::ranges::copy(types, sorted.begin());
    std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(types.size()));
    for (const auto& recipe : m_recipes)
        if (recipe.holder == holder &&
            std::ranges::equal(recipe.inputs,
                               std::span<const std::uint32_t>(sorted.data(), types.size())))
            return &recipe;
    return nullptr;
}

bool CookingTable::Fits(std::size_t holder, std::span<const std::uint32_t> types) const {
    if (types.empty() || types.size() > kCookInputs)
        return false;
    std::array<std::uint32_t, kCookInputs> sorted{};
    std::ranges::copy(types, sorted.begin());
    std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(types.size()));
    const std::span<const std::uint32_t> part(sorted.data(), types.size());
    return std::ranges::any_of(m_recipes, [&](const CookRecipe& recipe) {
        return recipe.holder == holder && Includes(recipe.inputs, part);
    });
}

CookStage CookingTable::StageOf(const CookRecipe& recipe, std::uint32_t progress) {
    if (progress < recipe.cook_units)
        return CookStage::Raw;
    return progress < recipe.cook_units + recipe.burn_units ? CookStage::Done : CookStage::Burnt;
}

} // namespace luminumbra::game
