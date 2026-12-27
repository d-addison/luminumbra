#include "PlaceItems.h"

#include "../world/GameSession.h"
#include "ItemCatalogue.h"
#include <nlohmann/json.hpp>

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
                PlaceItemLedger& ledger,
                std::size_t max_permanent) {
    namespace places = luminumbra::world::places;
    PlaceItemResult result;
    const auto* items = session.Items();
    if (!items)
        return result;
    // The things that never age out, placed ones and any other, count against the cap.
    std::size_t permanent = 0;
    for (const auto& [id, object] : session.GetGroundObjects().objects())
        permanent += object.despawn_after == 0 ? 1 : 0;
    for (const auto& arrangement : arrangements) {
        for (const auto& thing : arrangement.things) {
            if (thing.kind != places::ThingKind::Item)
                continue;
            // A find that lies hidden (under the dune, in the silt) is not an item on the
            // ground that anyone could pick up at once. It stays out of the world, and out of
            // the ledger, until the hiding exists.
            if (thing.hidden) {
                ++result.hidden;
                continue;
            }
            if (ledger.spawned.contains(thing.id)) {
                ++result.already;
                continue;
            }
            const auto* item = items->FindByName(thing.ref);
            if (!item) {
                ++result.unknown;
                continue;
            }
            if (permanent >= max_permanent) {
                ++result.capped;
                continue;
            }
            // Placed on purpose: never ages out, and keeps the arranged height (a bench top).
            if (session.SpawnPlacedGroundObject(
                    item->type, thing.x_mm, thing.y_mm, thing.z_mm, item->payload) == 0) {
                ++result.refused;
                continue;
            }
            ledger.spawned.insert(thing.id);
            ++permanent;
            ++result.spawned;
        }
    }
    return result;
}

} // namespace luminumbra::game
