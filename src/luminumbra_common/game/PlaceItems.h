#pragma once

// Things in a place that a player can pick up are real items: they go into the world through
// the same ground-object path as harvested food and are picked up like it. They stay where they
// were put, at the arranged height, until a player takes them; after that they are ordinary
// items and age out like any dropped item. Everything else in a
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

#include "../world/GroundObjectStore.h"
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
    int hidden = 0;  // hidden finds: left out of the world and the ledger for now
    int capped = 0;  // left out because the world already holds the most permanent objects
};

// Placed things never age out until a hand has had them, so they are kept to a share of the
// ground-object file budget (4 MiB; an object takes about 250 bytes): a quarter, which leaves the
// rest to ordinary drops. A thing that does not fit is not recorded and is tried again next call.
inline constexpr std::size_t kMaxPermanentObjects =
    ::Luminumbra::world::GroundObjectStore::kMaxFileBytes / 1024;

// Puts each item thing of the arrangements that is not in the ledger into the world and records
// it. Hidden things are skipped: a hidden find would otherwise lie in plain sight. Without an
// item catalogue nothing happens (an old world is left alone). The arranged heights come from the
// generator's ground before any edit, so call it when the world is made, not into dug ground.
PlaceItemResult
SpawnPlaceItems(::Luminumbra::world::GameSession& session,
                const std::vector<luminumbra::world::places::Arrangement>& arrangements,
                PlaceItemLedger& ledger,
                std::size_t max_permanent = kMaxPermanentObjects);

} // namespace luminumbra::game
