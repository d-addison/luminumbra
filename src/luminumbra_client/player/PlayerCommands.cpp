#include "player/PlayerCommands.h"

#include "luminumbra_common/core/SystemConfig.h"
#include "player/BindingRules.h"

#include <utility>

namespace Luminumbra::Client {

BodyCapture::KeyMap ResolvePlayerKeys(const luminumbra::core::SystemConfig& config) {
    BodyCapture::KeyMap keys{};
    for (const auto& def : kInputActionDefs)
        keys[static_cast<std::size_t>(def.action)] = config.keybind(def.name, def.default_key);
    return keys;
}

BodyMouseMap ResolveMouseButtons(const luminumbra::core::SystemConfig& config) {
    BodyMouseMap mouse = DefaultMouseButtons();
    const auto& saved = config.user().mouse_binds;
    for (const auto& def : kInputActionDefs) {
        const auto found = saved.find(def.name);
        if (found == saved.end() || !AcceptsMouseButton(def.action))
            continue;
        mouse[static_cast<std::size_t>(def.action)] =
            found->second >= 0 && found->second <= GLFW_MOUSE_BUTTON_LAST ? found->second
                                                                          : kNoMouseButton;
    }
    return mouse;
}

BodyActionSet ResolveToggles(const luminumbra::core::SystemConfig& config, BodyActionSet defaults) {
    const auto& saved = config.user().toggle_actions;
    for (const auto& def : kInputActionDefs) {
        const auto found = saved.find(def.name);
        if (found != saved.end() && BodyToggleable(def.action))
            defaults.set(static_cast<std::size_t>(def.action), found->second);
    }
    return defaults;
}

void PlayerCommands::ApplyInputEvent(InputAction action, int event, bool gameplay) {
    if (event == GLFW_PRESS && gameplay && action >= InputAction::FarmPlant &&
        action <= InputAction::FarmHarvest)
        m_farming.set(static_cast<std::size_t>(action));
}

void PlayerCommands::Clear() {
    m_farming.reset();
}

BodyActionSet PlayerCommands::TakeFarming() {
    return std::exchange(m_farming, {});
}
} // namespace Luminumbra::Client
