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
    for (const char* optional : {"sound", "model", "charger"})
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

ChargerRules Charger(const Json& object, const Containers::ContainerDefinition& definition) {
    Require(object.is_object() && object.size() == 2 && object.contains("source") &&
                object.contains("rate"),
            "a charger needs exactly a source and a rate");
    ChargerRules rules;
    const auto& source = object.at("source");
    Require(source.is_string(), "charger source must be a name");
    const auto name = source.get<std::string>();
    Require(name == "sun" || name == "wheel", "charger source must be sun or wheel");
    rules.source = name == "sun" ? ChargeSource::Sun : ChargeSource::Wheel;
    rules.rate = Number(object.at("rate"), 1, ItemContainers::kMaxChargeRate);
    // One place that takes loose cells and nothing else, so no other item can ever be charged
    // and no cell can sit beside another one in the same station.
    Require(definition.slots == 1 &&
                definition.allowed_tags == std::vector<std::string>{kCellTag} &&
                definition.denied_tags.empty() && !definition.lockable,
            definition.id + " is a charger and must be one unlocked place for power cells only");
    return rules;
}

ContainerBank Bank(const Json& row, const Containers::ContainerTables& tables) {
    Require(row.is_object() && row.size() == 5 && row.contains("probe_m"), "invalid bank keys");
    ContainerBank bank;
    bank.container = row.at("container").get<std::string>();
    Require(tables.definitions.Find(bank.container) != nullptr,
            "unknown container " + bank.container);
    bank.cell_m = Number(row.at("cell_m"), 32, 1024);
    bank.probe_m = Number(row.at("probe_m"), 2, 32);
    bank.search_m = Number(row.at("search_m"), 1, 32);
    Require(bank.probe_m <= bank.search_m, "the bank probes are further apart than its search");
    bank.reach_m = Number(row.at("reach_m"), 1, 8);
    Require(bank.search_m * 2 < bank.cell_m, "the bank search must stay inside its cell");
    return bank;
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
        Require(entry.is_object() && entry.contains("item"), "invalid loot keys");
        const auto name = entry.at("item").get<std::string>();
        const auto* item = items.FindByName(name);
        // Stacks preserve item state but cannot store a custom payload.
        Require(item && item->payload == 0, "no container can hold " + name);
        const bool individual = item->kind == ItemKind::Cell || item->socket.has_value();
        std::size_t keys = 3;
        for (const char* extra : {"charge", "damaged", "condition"})
            keys += entry.contains(extra) ? 1u : 0u;
        Require(entry.size() == keys && (individual || keys == 3) && entry.contains("min") &&
                    entry.contains("max"),
                "invalid loot keys");
        ContainerLoot one{.item = item->container_id,
                          .min = Number(entry.at("min"), 0, Containers::kMaxStackCount),
                          .max = Number(entry.at("max"), 1, Containers::kMaxStackCount),
                          .recovered = individual};
        if (entry.contains("charge")) {
            if (!item->cell)
                throw std::invalid_argument("only a power cell has a charge");
            one.charge = Number(entry.at("charge"), 0, item->cell->capacity);
        }
        if (entry.contains("damaged")) {
            Require(item->cell.has_value() && entry.at("damaged").is_boolean(),
                    "only a power cell can be damaged, as true or false");
            one.damaged = entry.at("damaged").get<bool>();
        }
        if (entry.contains("condition")) {
            Require(item->socket.has_value(), "only a socketed tool has a condition");
            one.condition = Number(entry.at("condition"), 1, 100);
        }
        // An individual item is one piece with a serial of its own; a stack would copy it.
        Require(!individual || one.max == 1, "recovered " + name + " is one piece at a time");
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
        const bool has_banks = document.is_object() && document.contains("banks");
        Require(document.is_object() && document.size() == (has_banks ? 4u : 3u) &&
                    Luminumbra::Core::JsonEquals(document.at("schema"), kSchema) &&
                    document.at("places").is_array() &&
                    (!has_banks || document.at("banks").is_array()),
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
            if (part.contains("charger"))
                candidate.chargers.emplace(id, Charger(part.at("charger"), *definition));
        }
        for (const auto& row : document.at("places")) {
            auto place = Place(row, items, *tables);
            Require(std::ranges::none_of(candidate.places,
                                         [&](const ContainerPlace& other) {
                                             return other.pool == place.pool &&
                                                    other.container == place.container;
                                         }),
                    "two rows for " + place.container + " beside " + place.pool);
            // A charger is never stocked: its one place is for whoever brings a cell.
            Require(!candidate.chargers.contains(place.container) || place.loot.empty(),
                    place.container + " is a charger and holds no loot");
            candidate.places.push_back(std::move(place));
        }
        if (has_banks) {
            const auto& banks = document.at("banks");
            Require(banks.size() <= kMaxBanks, "too many bank rows");
            for (const auto& row : banks) {
                auto bank = Bank(row, *tables);
                Require(std::ranges::none_of(candidate.banks,
                                             [&](const ContainerBank& other) {
                                                 return other.container == bank.container;
                                             }),
                        "two bank rows for " + bank.container);
                Require(!candidate.chargers.contains(bank.container) ||
                            candidate.chargers.at(bank.container).source == ChargeSource::Wheel,
                        bank.container + " stands beside water and needs a wheel source");
                candidate.banks.push_back(std::move(bank));
            }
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
