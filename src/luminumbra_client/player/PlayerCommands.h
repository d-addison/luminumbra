#pragma once

#include "player/BodyCapture.h"

namespace luminumbra::core {
class SystemConfig;
}

namespace Luminumbra::Client {

// The renderer consumes environment changes before drawing and HUD commands
// afterwards. Neither read drains the other queue.
struct PhotoEnvironmentCommands {
    float day = 0;
    int weather = 0;
};

struct PlayerHudCommands {
    bool codex = false;
    bool shutter = false;
    float aperture = 0;
    float focus = 0;
    float shutter_speed = 0;
    float iso = 0;
};

[[nodiscard]] BodyCapture::KeyMap ResolvePlayerKeys(const luminumbra::core::SystemConfig& config);

class PlayerCommands {
public:
    void ApplyInputEvent(InputAction action, int event, bool gameplay);
    void Clear();
    [[nodiscard]] bool PhotoActive() const {
        return m_photo;
    }
    [[nodiscard]] PhotoEnvironmentCommands TakeEnvironment();
    [[nodiscard]] PlayerHudCommands TakeHud();
    // The game owner decides whether and how to execute each requested verb.
    [[nodiscard]] BodyActionSet TakeFarming();

private:
    bool m_photo = false;
    PhotoEnvironmentCommands m_environment;
    PlayerHudCommands m_hud;
    BodyActionSet m_farming;
};
} // namespace Luminumbra::Client
