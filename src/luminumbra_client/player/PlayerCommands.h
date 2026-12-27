#pragma once

#include "player/BodyCapture.h"

#include <string>

namespace luminumbra::core {
class SystemConfig;
}

namespace Luminumbra::Client {

[[nodiscard]] BodyCapture::KeyMap ResolvePlayerKeys(const luminumbra::core::SystemConfig& config);
// The saved mouse button of each action over the compiled defaults.
[[nodiscard]] BodyMouseMap ResolveMouseButtons(const luminumbra::core::SystemConfig& config);
// Discard rejected overrides before taking a settings checkpoint or editing bindings.
void LoadKeyboardAndMouseBindings(luminumbra::core::SystemConfig& config, std::string& report);
// `defaults` with the player's saved hold-or-toggle choices applied.
[[nodiscard]] BodyActionSet ResolveToggles(const luminumbra::core::SystemConfig& config,
                                           BodyActionSet defaults = {});

class PlayerCommands {
public:
    void ApplyInputEvent(InputAction action, int event, bool gameplay);
    void Clear();
    // The game owner decides whether and how to execute each requested verb.
    [[nodiscard]] BodyActionSet TakeFarming();
    [[nodiscard]] std::size_t TakeSeedDrops();

private:
    BodyActionSet m_farming;
    std::size_t m_seedDrops = 0;
};
} // namespace Luminumbra::Client
