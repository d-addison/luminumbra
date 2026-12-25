#pragma once

// Plain shapes for things that have no model installed: how an item looks on the ground and in
// a hand, and the parts of a chest. A real kit replaces them.

#include "app/KitBrowser.h"

#include <array>
#include <cstdint>
#include <glm/vec3.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace luminumbra::game {
class ItemCatalogue;
}

namespace Luminumbra::Client::App {

struct StandInBox {
    glm::vec3 centre{};
    glm::vec3 half{};
};

// Boxes that share one mesh.
[[nodiscard]] std::shared_ptr<const Rendering::StaticMesh>
StandInMesh(std::string identity, std::span<const StandInBox> boxes);
[[nodiscard]] std::shared_ptr<const Rendering::StaticMaterial>
StandInMaterial(std::string identity,
                const std::array<double, 3>& color,
                double roughness,
                Rendering::StaticGrain grain,
                double metallic = 0.0);
[[nodiscard]] Rendering::StaticDraw
StandInDraw(std::string node,
            std::shared_ptr<const Rendering::StaticMesh> mesh,
            std::shared_ptr<const Rendering::StaticMaterial> material);

struct StandInItem {
    std::shared_ptr<const Rendering::StaticDrawSnapshot> draws; // centred on the origin
    double half_height = 0.0;
};
// The look that ItemDefinition::fallback names, or null for a name nobody drew. The same
// object every time.
[[nodiscard]] const StandInItem* FindStandInItem(std::string_view fallback);
// The installed model of an item, or its stand-in without one, with the sound of the item.
// Nothing for a type that the catalogue does not name either.
[[nodiscard]] std::optional<KitPlacement> ItemModel(std::optional<KitPlacement> installed,
                                                    const luminumbra::game::ItemCatalogue* items,
                                                    std::uint32_t type);

} // namespace Luminumbra::Client::App
