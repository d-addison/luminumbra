#pragma once

#include "app/KitBrowser.h"
#include "luminumbra_common/game/ItemCatalogue.h"

#include <filesystem>
#include <functional>
#include <string>

namespace Luminumbra::Client::App {

// The host join from kit browser placement requests to game items. The item catalogue is
// admitted against the reviewed parts-library pins, so each render reference names a part of
// a pinned kit. The kit browser itself never names game items.
class KitItemJoin {
public:
    // Throws std::invalid_argument with the admission refusal.
    KitItemJoin(luminumbra::game::ItemCatalogue items, luminumbra::game::PinnedKitParts pins);
    // Loads the runtime root's item catalogue and `parts-library`.
    static KitItemJoin Load(const std::filesystem::path& root);
    // The single item whose render reference names the requested part, joined under the same
    // manifest pin the browser verified. Throws std::invalid_argument with the refusal reason.
    [[nodiscard]] const luminumbra::game::ItemDefinition&
    Resolve(const KitPlacement& request) const;

private:
    luminumbra::game::ItemCatalogue items;
    luminumbra::game::PinnedKitParts pins;
};

using KitItemSpawn =
    std::function<bool(const luminumbra::game::ItemDefinition& item, const glm::dvec3& position)>;
using KitPlacementRefused = std::function<void(const std::string& reason)>;

// A kit browser placement handler. Each request loads a fresh join, so it follows reloaded
// pins and items, then spawns the resolved item at the requested position. A refused join or
// spawn reports its reason and returns false.
[[nodiscard]] KitBrowser::Placement
PlaceKitItems(std::function<KitItemJoin()> load, KitItemSpawn spawn, KitPlacementRefused refused);

} // namespace Luminumbra::Client::App
