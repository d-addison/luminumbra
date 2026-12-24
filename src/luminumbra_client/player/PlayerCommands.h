#pragma once

#include "player/BodyCapture.h"

namespace luminumbra::core {
class SystemConfig;
}

namespace Luminumbra::Client {

[[nodiscard]] BodyCapture::KeyMap ResolvePlayerKeys(const luminumbra::core::SystemConfig& config);

class PlayerCommands {
public:
    void ApplyInputEvent(InputAction action, int event, bool gameplay);
    void Clear();
    // The game owner decides whether and how to execute each requested verb.
    [[nodiscard]] BodyActionSet TakeFarming();

private:
    BodyActionSet m_farming;
};
} // namespace Luminumbra::Client
