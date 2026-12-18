#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Server {

// Checkpoint diagnostics only. These projections already feed the ecology slot.
// Keep them out of the lockstep message and the persisted authority format.
struct RegionalHashes {
    std::string regions, creatures, items, pages;
    bool operator==(const RegionalHashes&) const = default;

    static RegionalHashes Capture(const world::GameSession& session,
                                  const std::string& ledger_bytes,
                                  const std::string& page_bytes);

    void AppendTo(nlohmann::json& sub) const {
        sub["regions"] = regions;
        sub["creatures"] = creatures;
        sub["items"] = items;
        sub["pages"] = pages;
    }
};

} // namespace Luminumbra::Server
