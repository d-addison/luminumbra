#include "UiInputRouter.h"

namespace Luminumbra::Client::App {
namespace {
InputContextPolicy LegacyPolicy(const UiInputOwnership& ownership) {
    InputOwner owner = InputOwner::Gameplay;
    if (ownership.binding_capture || ownership.interactive_panel)
        owner = InputOwner::Developer;
    else if (ownership.rml_text_input)
        owner = InputOwner::RmlUi;
    else if (ownership.imgui_text_input || ownership.imgui_keyboard || ownership.imgui_mouse)
        owner = InputOwner::Developer;
    else if (ownership.modal_menu || ownership.rml_interaction || !ownership.in_world)
        owner = InputOwner::RmlUi;
    else if (ownership.free_camera)
        owner = InputOwner::FreeCamera;
    const bool captured = owner == InputOwner::Gameplay || owner == InputOwner::FreeCamera;
    return {owner,
            captured ? CursorMode::Captured : CursorMode::Visible,
            owner == InputOwner::RmlUi ? ownership.rml_text_input : ownership.imgui_text_input};
}
} // namespace
UiInputRouter::GameplayInputHold::GameplayInputHold(UiInputRouter& router, bool enabled)
    : m_router(router)
    , m_previous(router.m_gameplayInputHeld) {
    if (enabled && !m_previous) {
        m_router.m_gameplayInputHeld = true;
        m_router.m_contexts.ReleaseHeldInput();
    }
}
UiInputRouter::GameplayInputHold::~GameplayInputHold() {
    if (m_router.m_gameplayInputHeld != m_previous) {
        m_router.m_gameplayInputHeld = m_previous;
        m_router.m_contexts.ReleaseHeldInput();
    }
}
UiInputRouter::UiInputRouter()
    : m_legacyContext(m_contexts, LegacyPolicy(m_ownership))
    , m_consoleContext(m_contexts, {}) {
    m_contexts.Focus(m_legacyContext.Id());
    m_seenRevision = m_contexts.Revision();
}
UiInputService& UiInputRouter::Contexts() {
    return m_contexts;
}
bool UiInputRouter::SetOwnership(UiInputOwnership ownership) {
    const bool changed = m_ownership != ownership;
    if (changed) {
        const auto revision = Revision();
        m_contexts.SetWindowFocused(ownership.window_focused);
        const auto policy = LegacyPolicy(ownership);
        const bool opening_menu = ownership.modal_menu && !m_ownership.modal_menu;
        if (opening_menu) {
            m_modalMenu.emplace(m_contexts, policy);
            m_contexts.Focus(m_modalMenu->Id());
        } else if (!ownership.modal_menu) {
            m_modalMenu.reset();
        }
        // Keep the covered policy intact for Back. At capacity the host
        // itself takes the menu policy so a refused push cannot expose play.
        if (!m_modalMenu || !m_contexts.Update(m_modalMenu->Id(), policy))
            m_contexts.Update(m_legacyContext.Id(), policy);
        m_contexts.Update(m_consoleContext.Id(),
                          {InputOwner::Developer, CursorMode::Visible, ownership.imgui_text_input});
        if (ownership.console_open && (!m_ownership.console_open || opening_menu))
            m_contexts.Focus(m_consoleContext.Id());
        else if (!ownership.console_open && m_ownership.console_open) {
            if (m_contexts.Focused() == m_consoleContext.Id())
                m_contexts.Back();
            else
                m_contexts.Unfocus(m_consoleContext.Id());
        }
        m_ownership = ownership;
        // Rebinding and transitions between screens on the same backend also
        // invalidate pending actions, even if the effective policy was identical.
        if (revision == Revision())
            m_contexts.ReleaseHeldInput();
    }
    const bool capture_changed = m_seenRevision != m_contexts.Revision();
    m_seenRevision = m_contexts.Revision();
    return changed || capture_changed;
}
InputOwner UiInputRouter::Owner() const {
    return m_contexts.Owner();
}
KeyRoute UiInputRouter::Key(
    int key, int action, bool console_toggle, bool developer_shortcut, bool window_shortcut) {
    m_suppressCharacter = false;
    if (key < 0 || static_cast<std::size_t>(key) >= UiInputService::kKeyCount)
        return KeyRoute::Ignore;
    const auto index = static_cast<std::size_t>(key);
    if (action == 0) {
        m_contexts.KeyUp(key);
        m_consumedShortcutKeys.reset(index);
        return KeyRoute::Ignore;
    }
    m_contexts.KeyDown(key);
    const auto owner = Owner();
    if (m_gameplayInputHeld || owner == InputOwner::Unfocused ||
        m_consumedShortcutKeys.test(index) || m_contexts.KeyQuarantined(key)) {
        m_suppressCharacter = true;
        return KeyRoute::Ignore;
    }
    if (m_ownership.binding_capture) {
        m_suppressCharacter = true;
        return KeyRoute::Capture;
    }
    const bool printable = (key >= 32 && key <= 162) || (key >= 320 && key <= 334);
    const bool text = m_contexts.TextEntry();
    const auto consume = [&](KeyRoute route) {
        m_suppressCharacter = true;
        m_consumedShortcutKeys.set(index);
        return action == 1 ? route : KeyRoute::Ignore;
    };
    if (console_toggle && !(text && printable))
        return consume(KeyRoute::ConsoleToggle);
    if (action == 1 && key == 256 && (owner == InputOwner::Developer || m_ownership.rml_debugger))
        return KeyRoute::DeveloperEscape;
    if (!text && action == 1 && developer_shortcut)
        return consume(KeyRoute::DeveloperShortcut);
    if (!text && window_shortcut)
        return consume(KeyRoute::WindowShortcut);
    if (owner == InputOwner::Developer)
        return KeyRoute::Developer;
    if (owner == InputOwner::RmlUi)
        return KeyRoute::RmlUi;
    if (owner == InputOwner::FreeCamera)
        return KeyRoute::FreeCamera;
    return KeyRoute::Gameplay;
}
InputOwner UiInputRouter::Character(unsigned int codepoint) const {
    const auto owner = NavigationOwner();
    if (m_suppressCharacter || codepoint > 0x10ffff ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff) ||
        (owner != InputOwner::Developer && owner != InputOwner::RmlUi))
        return InputOwner::Unfocused;
    return owner;
}
InputOwner UiInputRouter::MouseButton(int button, bool down) {
    if (!down) {
        m_contexts.ButtonUp(button);
        return InputOwner::Unfocused;
    }
    m_contexts.ButtonDown(button);
    return m_contexts.ButtonQuarantined(button) ? InputOwner::Unfocused : PointerOwner();
}
InputOwner UiInputRouter::PointerOwner() const {
    return m_gameplayInputHeld ? InputOwner::Unfocused : Owner();
}
InputOwner UiInputRouter::NavigationOwner() const {
    return m_ownership.binding_capture ? InputOwner::Unfocused : PointerOwner();
}
bool UiInputRouter::LegacyScreenFocused() const {
    const auto owner = NavigationOwner();
    // The loading screen hosts its own ImGui cancel button. It remains part
    // of the root screen while a panel, text field or nested menu does not.
    const bool screen =
        owner == InputOwner::RmlUi ||
        (!m_ownership.in_world && owner == InputOwner::Developer && !m_ownership.interactive_panel);
    return screen && m_contexts.Focused() == m_legacyContext.Id() && !m_ownership.rml_debugger &&
           !m_contexts.TextEntry();
}
bool UiInputRouter::BackFromRegisteredLayer() {
    const auto current = m_contexts.Focused();
    if (NavigationOwner() == InputOwner::Unfocused || current == m_legacyContext.Id() ||
        current == m_consoleContext.Id() || (m_modalMenu && current == m_modalMenu->Id()))
        return false;
    return m_contexts.Back();
}
bool UiInputRouter::GameplayAllowed() const {
    return !m_gameplayInputHeld && Owner() == InputOwner::Gameplay;
}
bool UiInputRouter::WorldShortcutsAllowed() const {
    const auto owner = NavigationOwner();
    return m_ownership.in_world && !m_ownership.rml_interaction && !m_ownership.modal_menu &&
           !m_contexts.TextEntry() &&
           (owner == InputOwner::Gameplay || owner == InputOwner::FreeCamera ||
            owner == InputOwner::Developer);
}
bool UiInputRouter::GameplayKeyAllowed(int key) const {
    return !m_gameplayInputHeld && m_contexts.GameplayKeyAllowed(key) &&
           !m_consumedShortcutKeys.test(static_cast<std::size_t>(key));
}
bool UiInputRouter::FreeCameraKeyAllowed(int key) const {
    return key >= 0 && static_cast<std::size_t>(key) < UiInputService::kKeyCount &&
           PointerOwner() == InputOwner::FreeCamera && !m_contexts.KeyQuarantined(key) &&
           !m_consumedShortcutKeys.test(static_cast<std::size_t>(key));
}
bool UiInputRouter::GameplayMouseAllowed() const {
    return GameplayAllowed();
}
bool UiInputRouter::CursorCaptured() const {
    return m_contexts.Cursor() == CursorMode::Captured;
}
std::uint64_t UiInputRouter::Revision() const {
    return m_contexts.Revision();
}
} // namespace Luminumbra::Client::App
