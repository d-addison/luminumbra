#include "player/PlayerCommands.h"

#include "luminumbra_common/core/SystemConfig.h"

#include <utility>

namespace Luminumbra::Client {

BodyCapture::KeyMap ResolvePlayerKeys(const luminumbra::core::SystemConfig& config) {
    BodyCapture::KeyMap keys{};
    for (const auto& def : kInputActionDefs)
        keys[static_cast<std::size_t>(def.action)] = config.keybind(def.name, def.default_key);
    return keys;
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
