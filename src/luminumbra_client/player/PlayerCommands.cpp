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
    const bool press = event == GLFW_PRESS;
    if (press && action == InputAction::TogglePhotoMode) {
        Clear();
        m_photo = !m_photo;
    }
    if (press && action == InputAction::ToggleCodex)
        m_hud.codex = true;
    if (press && gameplay && !m_photo && action >= InputAction::FarmPlant &&
        action <= InputAction::FarmHarvest)
        m_farming.set(static_cast<std::size_t>(action));
    if (!m_photo || (!press && event != GLFW_REPEAT))
        return;
    if (press && action == InputAction::Shutter)
        m_hud.shutter = true;
    if (press && action == InputAction::PhotoWeatherCycle)
        ++m_environment.weather;
    // Only the continuous controls ramp on keyboard repeat.
    const auto nudge = [action](InputAction up, InputAction down, float step) {
        return action == up ? step : action == down ? -step : 0.0f;
    };
    using enum InputAction;
    m_hud.aperture += nudge(LensApertureUp, LensApertureDown, 0.3f);
    m_hud.focus += nudge(LensFocusUp, LensFocusDown, 0.25f);
    m_hud.shutter_speed += nudge(LensShutterUp, LensShutterDown, 0.333f);
    m_hud.iso += nudge(LensIsoUp, LensIsoDown, 0.333f);
    m_environment.day += nudge(PhotoTodForward, PhotoTodBack, 0.02f);
}

void PlayerCommands::Clear() {
    m_environment = {};
    m_hud = {};
    m_farming.reset();
}

PhotoEnvironmentCommands PlayerCommands::TakeEnvironment() {
    return std::exchange(m_environment, {});
}

PlayerHudCommands PlayerCommands::TakeHud() {
    return std::exchange(m_hud, {});
}

BodyActionSet PlayerCommands::TakeFarming() {
    return std::exchange(m_farming, {});
}
} // namespace Luminumbra::Client
