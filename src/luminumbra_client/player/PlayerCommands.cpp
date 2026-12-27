#include "player/PlayerCommands.h"

#include "luminumbra_common/core/SystemConfig.h"
#include "player/BindingRules.h"

#include <map>
#include <utility>

namespace Luminumbra::Client {

namespace {
using Overrides = std::map<std::string, int>;

// Try each edit together with the moves it depends on. A duplicate must not
// break a valid swap or leave only part of a chain installed.
template<class Accepts, class MayShare>
std::array<int, kInputActionCount> ResolveBindings(const Overrides& saved,
                                                   const std::array<int, kInputActionCount>& base,
                                                   Accepts accepts,
                                                   MayShare may_share) {
    auto requested = base;
    for (const auto& def : kInputActionDefs) {
        const auto found = saved.find(def.name);
        if (ListedInSettings(def.action) && found != saved.end() &&
            accepts(def.action, found->second))
            requested[static_cast<std::size_t>(def.action)] = found->second;
    }
    const auto move = [&](const auto& self, auto& candidate, std::size_t i) -> bool {
        if (candidate[i] == requested[i])
            return false; // An unchanged default or an already assigned binding cannot move.
        candidate[i] = requested[i];
        if (candidate[i] < 0)
            return true;
        for (std::size_t j = 0; j < candidate.size(); ++j) {
            if (i != j && candidate[i] == candidate[j] &&
                !may_share(kInputActionDefs[i].action, kInputActionDefs[j].action) &&
                !self(self, candidate, j))
                return false;
        }
        return true;
    };
    auto result = base;
    for (std::size_t i = 0; i < result.size(); ++i) {
        if (result[i] == requested[i])
            continue;
        auto candidate = result;
        if (move(move, candidate, i))
            result = candidate;
    }
    return result;
}
} // namespace

BodyCapture::KeyMap ResolvePlayerKeys(const luminumbra::core::SystemConfig& config) {
    return ResolveBindings(
        config.user().keybinds, BodyCapture::DefaultKeys(), AcceptsKey, MayShareKey);
}

BodyMouseMap ResolveMouseButtons(const luminumbra::core::SystemConfig& config) {
    const auto valid = [](InputAction action, int button) {
        return AcceptsMouseButton(action) && button >= kNoMouseButton &&
               button <= GLFW_MOUSE_BUTTON_LAST;
    };
    return ResolveBindings(config.user().mouse_binds, DefaultMouseButtons(), valid, MayShareButton);
}

void LoadKeyboardAndMouseBindings(luminumbra::core::SystemConfig& config, std::string& report) {
    const auto repair = [&](Overrides& saved, const auto& resolved, const char* device) {
        for (const auto& def : kInputActionDefs) {
            const auto found = saved.find(def.name);
            if (found == saved.end() || !ListedInSettings(def.action) ||
                found->second == resolved[static_cast<std::size_t>(def.action)])
                continue;
            saved.erase(found);
            if (!report.empty())
                report += "; ";
            report += std::string(device) + ActionLabel(def.action) + " restored to default";
        }
    };
    repair(config.user().keybinds, ResolvePlayerKeys(config), "Keyboard ");
    repair(config.user().mouse_binds, ResolveMouseButtons(config), "Mouse ");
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
    if (event != GLFW_PRESS || !gameplay)
        return;
    if (action == InputAction::FarmDropSeed)
        ++m_seedDrops;
    if (action >= InputAction::FarmPlant && action <= InputAction::FarmHarvest)
        m_farming.set(static_cast<std::size_t>(action));
}

void PlayerCommands::Clear() {
    m_farming.reset();
    m_seedDrops = 0;
}

std::size_t PlayerCommands::TakeSeedDrops() {
    return std::exchange(m_seedDrops, 0);
}

BodyActionSet PlayerCommands::TakeFarming() {
    return std::exchange(m_farming, {});
}
} // namespace Luminumbra::Client
