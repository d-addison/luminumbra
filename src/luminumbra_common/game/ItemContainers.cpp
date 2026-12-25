#include "ItemContainers.h"

#include "ItemCatalogue.h"
#include "StrictItemJson.h"
#include "core/JsonCompare.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace luminumbra::game {
namespace {
using Json = nlohmann::json;
namespace Containers = Luminumbra::Containers;

void Require(bool ok, const std::string& reason) {
    if (!ok)
        throw std::invalid_argument(reason);
}

std::uint32_t Number(const Json& value, std::uint32_t least, std::uint32_t most) {
    Require(value.is_number_unsigned() && value.get<std::uint64_t>() >= least &&
                value.get<std::uint64_t>() <= most,
            "expected a whole number in " + std::to_string(least) + ".." + std::to_string(most));
    return value.get<std::uint32_t>();
}

ContainerBody Body(const Json& part) {
    std::size_t keys = 3;
    for (const char* optional : {"sound", "model"})
        keys += part.contains(optional) ? 1u : 0u;
    Require(part.size() == keys, "invalid part keys");
    const auto& size = part.at("size_mm");
    Require(size.is_array() && size.size() == 3, "size_mm needs three numbers");
    ContainerBody body;
    for (std::size_t axis = 0; axis < 3; ++axis)
        body.half_mm[axis] = static_cast<std::int32_t>(Number(size[axis], 100, 4000) / 2);
    if (part.contains("sound")) {
        body.sound = part.at("sound").get<std::string>();
        Require(Containers::IsValidId(body.sound), "invalid sound material");
    }
    if (part.contains("model")) {
        body.model = part.at("model").get<std::string>();
        Require(ParseKitPartReference(body.model).has_value(),
                "malformed model, expected a kit part as <kit key>:<part id>");
    }
    return body;
}

ContainerPlace
Place(const Json& row, const ItemCatalogue& items, const Containers::ContainerTables& tables) {
    Require(row.is_object() && row.size() == 3, "invalid place keys");
    ContainerPlace place;
    place.pool = row.at("pool").get<std::string>();
    place.container = row.at("container").get<std::string>();
    Require(Containers::IsValidId(place.pool), "invalid pool name");
    const auto* definition = tables.definitions.Find(place.container);
    Require(definition != nullptr, "unknown container " + place.container);
    const auto& loot = row.at("loot");
    Require(loot.is_array() && loot.size() <= definition->slots,
            "more kinds of loot than places in " + place.container);
    auto fullest = Containers::MakeContainer(*definition);
    for (const auto& entry : loot) {
        Require(entry.is_object() && entry.size() == 3, "invalid loot keys");
        const auto name = entry.at("item").get<std::string>();
        const auto* item = items.FindByName(name);
        // A stack holds only the kind of an item, so one with a payload would lose it.
        Require(item && item->payload == 0, "no container can hold " + name);
        ContainerLoot one{.item = item->container_id,
                          .min = Number(entry.at("min"), 0, Containers::kMaxStackCount),
                          .max = Number(entry.at("max"), 1, Containers::kMaxStackCount)};
        Require(one.min <= one.max, "min is above max for " + name);
        Require(one.max <= item->stack, "more than one stack of " + name);
        fullest.store.slots[place.loot.size()] = {one.item, one.max};
        place.loot.push_back(std::move(one));
    }
    Require(Containers::StoreMassG(fullest.store, tables.items) <= definition->max_mass_g &&
                Containers::StoreVolumeMl(fullest.store, tables.items) <= definition->max_volume_ml,
            "the loot does not fit into " + place.container);
    return place;
}
} // namespace

bool ItemContainers::parse(std::string_view bytes,
                           const ItemCatalogue& items,
                           ItemContainers& out,
                           std::string& error) {
    try {
        Require(!bytes.empty() && bytes.size() <= ItemCatalogue::kMaxBytes, "empty or oversized");
        const auto document = detail::ParseUniqueKeys(bytes);
        Require(document.is_object() && document.size() == 3 &&
                    Luminumbra::Core::JsonEquals(document.at("schema"), kSchema) &&
                    document.at("places").is_array(),
                "invalid root or schema");
        ItemContainers candidate;
        auto tables = std::make_shared<Containers::ContainerTables>();
        tables->items = items.ContainerTraits();
        std::string refusal;
        Require(tables->definitions.AddFromKitJson(document, refusal), refusal);
        for (const auto& part : document.at("parts")) {
            const auto id = part.at("id").get<std::string>();
            const auto* definition = tables->definitions.Find(id);
            Require(definition != nullptr, id + " is no container");
            Require(definition->slots <= kMaxSlots, id + " has more places than its screen");
            candidate.bodies.emplace(id, Body(part));
        }
        for (const auto& row : document.at("places")) {
            auto place = Place(row, items, *tables);
            Require(std::ranges::find(candidate.places, place.pool, &ContainerPlace::pool) ==
                        candidate.places.end(),
                    "two containers for " + place.pool);
            candidate.places.push_back(std::move(place));
        }
        candidate.tables = std::move(tables);
        out = std::move(candidate);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Containers: ") + exception.what();
        return false;
    }
}
} // namespace luminumbra::game
