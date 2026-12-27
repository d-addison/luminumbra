#include "MakingTable.h"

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

bool HasTool(const ItemCatalogue& items, const std::string& action) {
    return std::ranges::any_of(items.Types(), [&](const auto& entry) {
        const auto* item = items.FindByName(entry.second);
        return item && item->kind == ItemKind::Tool && item->tool_action == action;
    });
}

MakeAmount Amount(const ItemCatalogue& items, const Json& row, const char* what) {
    Require(row.is_object() && row.size() == 2, std::string("invalid ") + what);
    const auto& name = Member(row, "item");
    Require(name.is_string(), std::string(what) + " must name an item");
    const auto* item = items.FindByName(name.get_ref<const std::string&>());
    Require(item != nullptr && item->payload == 0, std::string(what) + " names an unknown item");
    return {item->container_id, Number(Member(row, "count"), 1, MakingTable::kMaxCount, "count")};
}

} // namespace

bool MakingTable::parse(std::string_view bytes,
                        const ItemCatalogue& items,
                        MakingTable& out,
                        std::string& error) {
    try {
        Require(!bytes.empty() && bytes.size() <= ItemCatalogue::kMaxBytes, "empty or oversized");
        const auto document = detail::ParseUniqueKeys(bytes);
        Require(document.is_object() && document.size() == 3 &&
                    Luminumbra::Core::JsonEquals(Member(document, "schema"), kSchema),
                "invalid root or schema");
        MakingTable table;

        const auto& repair = Member(document, "repair");
        Require(repair.is_object() && repair.size() == 2, "invalid repair keys");
        table.m_repair_gain = Number(Member(repair, "gain"), 1, 100, "gain");
        table.m_repair_ticks = Number(Member(repair, "ticks"), 1, kMaxTicks, "ticks");

        const auto& recipes = Member(document, "recipes");
        Require(recipes.is_array() && !recipes.empty() && recipes.size() <= kMaxRecipes,
                "invalid recipes");
        for (const auto& row : recipes) {
            Require(row.is_object() && (row.size() == 6 || row.size() == 7) &&
                        IdValid(Member(row, "id")),
                    "invalid recipe keys");
            MakeRecipe recipe;
            recipe.id = row.at("id").get<std::string>();
            Require(std::ranges::none_of(
                        table.m_recipes,
                        [&](const MakeRecipe& other) { return other.id == recipe.id; }),
                    "recipe named twice: " + recipe.id);
            const auto& place = Member(row, "place");
            Require(place.is_string() && (place == "hand" || place == "fire"),
                    "place must be hand or fire");
            recipe.place = place == "fire" ? MakePlace::Fire : MakePlace::Hand;
            recipe.level = static_cast<std::uint8_t>(Number(Member(row, "level"), 1, 3, "level"));
            recipe.ticks = Number(Member(row, "ticks"), 1, kMaxTicks, "ticks");

            const auto& inputs = Member(row, "inputs");
            Require(inputs.is_array() && !inputs.empty() && inputs.size() <= kMaxInputs,
                    "recipe " + recipe.id + " has no inputs or too many");
            for (const auto& entry : inputs) {
                auto input = Amount(items, entry, "input");
                const auto* item = items.FindByContainerId(input.item_id);
                Require(item && item->kind == ItemKind::Plain,
                        "recipe " + recipe.id + " uses up something that is not a plain item");
                Require(std::ranges::none_of(recipe.inputs,
                                             [&](const MakeAmount& other) {
                                                 return other.item_id == input.item_id;
                                             }),
                        "recipe " + recipe.id + " names an input twice");
                recipe.inputs.push_back(std::move(input));
            }
            recipe.output = Amount(items, Member(row, "output"), "output");

            if (row.contains("tool")) {
                const auto& tool = Member(row, "tool");
                Require(tool.is_string(), "tool must name an action");
                recipe.tool = tool.get<std::string>();
                Require(HasTool(items, recipe.tool),
                        "recipe " + recipe.id + " needs a tool that no item is");
            } else {
                Require(row.size() == 6, "invalid recipe keys");
            }
            table.m_recipes.push_back(std::move(recipe));
        }
        out = std::move(table);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Making table: ") + exception.what();
        return false;
    }
}

} // namespace luminumbra::game
