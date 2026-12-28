#pragma once

#include "ItemCatalogue.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <glm/glm.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace luminumbra::game {

// A request to place one pinned kit part. The engine's kit browser never names game items;
// the host adapts its own request to this, and the game owns the join to items.
struct KitPartRequest {
    std::string bundle, part;
    std::string pin; // The bundle's manifest pin, so the join checks the same review.
    glm::dvec3 position{};
};

// The join from kit part requests to game items. The item catalogue is admitted against the
// reviewed parts-library pins, so each render reference names a part of a pinned kit.
class KitItemJoin {
public:
    // Throws std::invalid_argument with the admission refusal.
    KitItemJoin(ItemCatalogue items, PinnedKitParts pins);
    // Loads the runtime root's item catalogue and `parts-library`.
    static KitItemJoin Load(const std::filesystem::path& root);
    // The single item whose render reference names the requested part, joined under the same
    // manifest pin the browser verified. Throws std::invalid_argument with the refusal reason.
    [[nodiscard]] const ItemDefinition& Resolve(const KitPartRequest& request) const;
    // The pinned kit part that an item type renders, at the origin. Empty for a type that is
    // unknown or has no render reference.
    [[nodiscard]] std::optional<KitPartRequest> PartOf(std::uint32_t type) const;
    // Every item type that PartOf knows a part for, in ascending order.
    [[nodiscard]] std::vector<std::uint32_t> TypesWithParts() const;

private:
    ItemCatalogue items;
    PinnedKitParts pins;
};

using KitItemSpawn = std::function<bool(const ItemDefinition& item, const glm::dvec3& position)>;
using KitPlacementRefused = std::function<void(const std::string& reason)>;

// A kit part placement handler. Each request loads a fresh join, so it follows reloaded
// pins and items, then spawns the resolved item at the requested position. A refused join or
// spawn reports its reason and returns false.
using KitPartPlacement = std::function<bool(const KitPartRequest& request)>;
[[nodiscard]] KitPartPlacement
PlaceKitItems(std::function<KitItemJoin()> load, KitItemSpawn spawn, KitPlacementRefused refused);

// Header-only: a game source compiled into an engine target would add its own include edge.

inline KitItemJoin::KitItemJoin(ItemCatalogue catalogue, PinnedKitParts pinned)
    : items(std::move(catalogue))
    , pins(std::move(pinned)) {
    std::string error;
    if (!items.ValidateGameAdmission(pins, error))
        throw std::invalid_argument(error);
}

inline KitItemJoin KitItemJoin::Load(const std::filesystem::path& root) {
    ItemCatalogue catalogue;
    PinnedKitParts pinned;
    std::string error;
    if (!ItemCatalogue::load(root / ItemCatalogue::kRelativePath, catalogue, error) ||
        !PinnedKitParts::LoadPartsLibrary(root / "parts-library", pinned, error))
        throw std::invalid_argument(error);
    return {std::move(catalogue), std::move(pinned)};
}

inline const ItemDefinition& KitItemJoin::Resolve(const KitPartRequest& request) const {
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

inline std::optional<KitPartRequest> KitItemJoin::PartOf(std::uint32_t type) const {
    const auto* item = items.FindByType(type);
    if (!item || !item->render)
        return std::nullopt;
    const auto part = ParseKitPartReference(item->render->model_id);
    if (!part)
        return std::nullopt;
    const auto* pin = pins.Pin(part->kit);
    if (!pin)
        return std::nullopt;
    return KitPartRequest{std::string(part->kit), std::string(part->part), *pin};
}

inline std::vector<std::uint32_t> KitItemJoin::TypesWithParts() const {
    std::vector<std::uint32_t> types;
    for (const auto& [type, name] : items.Types())
        if (PartOf(type))
            types.push_back(type);
    return types;
}

inline KitPartPlacement
PlaceKitItems(std::function<KitItemJoin()> load, KitItemSpawn spawn, KitPlacementRefused refused) {
    return [load = std::move(load), spawn = std::move(spawn), refused = std::move(refused)](
               const KitPartRequest& request) {
        try {
            const auto join = load();
            const auto& item = join.Resolve(request);
            // A power cell or a socketed tool is one individual item with a serial from the
            // world's allocator. A kit can only say "a thing of this kind", so it never makes one.
            if (item.kind == ItemKind::Cell || item.socket) {
                refused(item.id + " is an individual item and a kit cannot place it.");
                return false;
            }
            if (spawn(item, request.position))
                return true;
            refused("The world refused to place " + item.id + ".");
        } catch (const std::exception& error) {
            refused(error.what());
        }
        return false;
    };
}

} // namespace luminumbra::game
