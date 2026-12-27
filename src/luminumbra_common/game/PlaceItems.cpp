#include "PlaceItems.h"

#include "../world/GameSession.h"
#include "ItemCatalogue.h"
#include "nlohmann/json.hpp"

namespace luminumbra::game {

std::string PlaceItemLedger::ToJson() const {
    nlohmann::json array = nlohmann::json::array();
    for (const auto id : spawned) // std::set: ascending
        array.push_back(id);
    return array.dump();
}

bool PlaceItemLedger::FromJson(std::string_view text, PlaceItemLedger& out, std::string& error) {
    const auto json = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (json.is_discarded() || !json.is_array()) {
        error = "ledger must be a JSON array";
        return false;
    }
    PlaceItemLedger read;
    for (const auto& item : json) {
        if (!item.is_number_unsigned()) {
            error = "ledger ids must be unsigned integers";
            return false;
        }
        read.spawned.insert(item.get<std::uint64_t>());
    }
    out = std::move(read);
    return true;
}

PlaceItemResult
SpawnPlaceItems(::Luminumbra::world::GameSession& session,
                const std::vector<luminumbra::world::places::Arrangement>& arrangements,
                PlaceItemLedger& ledger) {
    namespace places = luminumbra::world::places;
    PlaceItemResult result;
    const auto* items = session.Items();
    if (!items)
        return result;
    for (const auto& arrangement : arrangements) {
        for (const auto& thing : arrangement.things) {
            if (thing.kind != places::ThingKind::Item)
                continue;
            if (ledger.spawned.contains(thing.id)) {
                ++result.already;
                continue;
            }
            const auto* item = items->FindByName(thing.ref);
            if (!item) {
                ++result.unknown;
                continue;
            }
            if (session.SpawnGroundObject(item->type,
                                          thing.x_mm,
                                          thing.y_mm,
                                          thing.z_mm,
                                          item->despawn_after,
                                          item->payload) == 0) {
                ++result.refused;
                continue;
            }
            ledger.spawned.insert(thing.id);
            ++result.spawned;
        }
    }
    return result;
}

} // namespace luminumbra::game
