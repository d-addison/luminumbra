#pragma once

#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/ItemContainers.h"

#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <utility>

namespace Luminumbra::TestSupport {

// Keep the real stack limits, loot and container definitions. Five ticks lets a batch
// expire between two actions in an ordinary session.
inline std::shared_ptr<const luminumbra::game::ItemCatalogue> StatefulItems() {
    using luminumbra::game::ItemCatalogue;
    const auto root = Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream input((root / ItemCatalogue::kRelativePath).string(), std::ios::binary);
    auto document = nlohmann::json::parse(input);
    auto& rows = document.at("items");
    for (auto& row : rows) {
        if (row.at("id").get<std::string>() == "berries") {
            row.at("keep_ticks") = 5;
        }
    }
    const nlohmann::json tool{{"id", "axe"},
                              {"kind", "tool"},
                              {"tool_action", "chop"},
                              {"repair_material", "stone"},
                              {"wear_per_use", 2},
                              {"mass_g", 500},
                              {"volume_ml", 450},
                              {"despawn_after", 1},
                              {"payload", 0}};
    rows.insert(rows.begin(), tool);
    const auto containers = root / luminumbra::game::ItemContainers::kRelativePath;
    std::ifstream boxes(containers.string(), std::ios::binary);
    ItemCatalogue items;
    std::string error;
    if (!ItemCatalogue::parse(document.dump() + "\n", items, error) ||
        !items.AddContainers(nlohmann::json::parse(boxes).dump(), error)) {
        throw std::runtime_error(error);
    }
    return std::make_shared<const ItemCatalogue>(std::move(items));
}

} // namespace Luminumbra::TestSupport
