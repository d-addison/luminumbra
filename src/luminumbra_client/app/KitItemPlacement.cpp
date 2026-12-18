#include "app/KitItemPlacement.h"

#include <stdexcept>

namespace Luminumbra::Client::App {
using luminumbra::game::ItemCatalogue;
using luminumbra::game::ItemDefinition;
using luminumbra::game::PinnedKitParts;

KitItemJoin::KitItemJoin(ItemCatalogue catalogue, PinnedKitParts pinned)
    : items(std::move(catalogue))
    , pins(std::move(pinned)) {
    std::string error;
    if (!items.ValidateGameAdmission(pins, error))
        throw std::invalid_argument(error);
}

KitItemJoin KitItemJoin::Load(const std::filesystem::path& root) {
    ItemCatalogue catalogue;
    PinnedKitParts pinned;
    std::string error;
    if (!ItemCatalogue::load(root / ItemCatalogue::kRelativePath, catalogue, error) ||
        !PinnedKitParts::LoadLibrary(root / "parts-library", pinned, error))
        throw std::invalid_argument(error);
    return {std::move(catalogue), std::move(pinned)};
}

const ItemDefinition& KitItemJoin::Resolve(const KitPlacement& request) const {
    const auto model = request.bundle + ":" + request.part;
    const auto* pin = pins.Pin(request.bundle);
    if (!pin)
        throw std::invalid_argument("Kit " + request.bundle +
                                    " is not pinned in the parts library.");
    if (*pin != request.pin)
        throw std::invalid_argument("Kit " + request.bundle +
                                    " differs from the reviewed parts library pin.");
    if (!pins.Contains(request.bundle, request.part))
        throw std::invalid_argument("Pinned kit has no part " + model + ".");
    const auto named = items.FindByModel(model);
    if (named.empty())
        throw std::invalid_argument("No game item renders " + model + ".");
    if (named.size() > 1)
        throw std::invalid_argument("Several game items render " + model + ", starting with " +
                                    named[0]->id + " and " + named[1]->id + ".");
    return *named.front();
}

KitBrowser::Placement
PlaceKitItems(std::function<KitItemJoin()> load, KitItemSpawn spawn, KitPlacementRefused refused) {
    return [load = std::move(load), spawn = std::move(spawn), refused = std::move(refused)](
               const KitPlacement& request) {
        try {
            const auto join = load();
            const auto& item = join.Resolve(request);
            if (spawn(item, request.position))
                return true;
            refused("The world refused to place " + item.id + ".");
        } catch (const std::exception& error) {
            refused(error.what());
        }
        return false;
    };
}

} // namespace Luminumbra::Client::App
