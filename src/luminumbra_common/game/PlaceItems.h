#pragma once

// Things in a place that a player can pick up are real items: they go into the world through
// the same ground-object path as harvested food and are picked up like it. They stay where they
// were put, at the arranged height, until a player takes them. Everything else in a
// place (kit parts, plants, wear) is drawn, never stored.
//
// The arrangement itself is never saved. What is saved is the ledger: the ids of the items
// that were already put into the world. An item that was picked up or moved is therefore not
// put there a second time when the world is loaded again or a player joins.

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "../world/PlaceArranger.h"

namespace Luminumbra::world {
class GameSession;
}

namespace luminumbra::game {

struct PlaceItemLedger {
    std::set<std::uint64_t> spawned; // ids of arranged item things already in the world

    // Sorted decimal array, e.g. [3,17]. Stable bytes for the same set.
    [[nodiscard]] std::string ToJson() const;
    static bool FromJson(std::string_view text, PlaceItemLedger& out, std::string& error);
};

struct PlaceItemResult {
    int spawned = 0;
    int already = 0; // in the ledger
    int unknown = 0; // item names the catalogue does not have
    int refused = 0; // the session refused the spawn
};

// Puts each item thing of the arrangements that is not in the ledger into the world and records
// it. Without an item catalogue nothing happens (an old world is left alone).
PlaceItemResult
SpawnPlaceItems(::Luminumbra::world::GameSession& session,
                const std::vector<luminumbra::world::places::Arrangement>& arrangements,
                PlaceItemLedger& ledger);

} // namespace luminumbra::game
