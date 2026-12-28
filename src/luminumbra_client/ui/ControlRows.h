#pragma once

// The rows of the Controls page. They come from kInputActionDefs, so an action added there
// is listed, shown and rebindable without a change to the screen.

#include "player/BindingRules.h"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace Luminumbra::Client::UI {

// The present order of the page; every other listed action follows in enum order.
[[nodiscard]] inline std::vector<InputAction> ControlRowOrder() {
    constexpr std::array first = {InputAction::ToggleFreeCamera,
                                  InputAction::Screenshot,
                                  InputAction::MoveForward,
                                  InputAction::MoveBack,
                                  InputAction::MoveLeft,
                                  InputAction::MoveRight,
                                  InputAction::Jump,
                                  InputAction::Crouch,
                                  InputAction::Sprint,
                                  InputAction::NoclipUp,
                                  InputAction::NoclipDown,
                                  InputAction::TerrainDig,
                                  InputAction::TerrainFill,
                                  InputAction::Interact,
                                  InputAction::InteractOther,
                                  InputAction::FarmPlant,
                                  InputAction::FarmCycleSpecies,
                                  InputAction::FarmDropSeed,
                                  InputAction::FarmWater,
                                  InputAction::FarmFertilize,
                                  InputAction::FarmHarvest};
    std::vector<InputAction> order(first.begin(), first.end());
    for (const auto& def : kInputActionDefs) {
        if (ListedInSettings(def.action) &&
            std::find(first.begin(), first.end(), def.action) == first.end())
            order.push_back(def.action);
    }
    return order;
}

// The first chip shows the key and mouse button, the second the controller button.
[[nodiscard]] inline std::string ControlRowsRml() {
    std::string rml;
    for (const auto action : ControlRowOrder()) {
        const std::string name = kInputActionDefs[static_cast<std::size_t>(action)].name;
        rml += "<div class=\"keybind-row keybind-rebind\" data-action=\"" + name +
               "\"><span class=\"keybind-label\">" + ActionLabel(action) +
               "</span><span class=\"keybind-chip\" id=\"kb_" + name +
               "\"></span><span class=\"keybind-chip keybind-pad\" id=\"pad_" + name +
               "\" data-pad-action=\"" + name + "\"></span></div>";
    }
    return rml;
}

} // namespace Luminumbra::Client::UI
