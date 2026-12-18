#include "UiInputService.h"

#include <cmath>
#include <limits>
#include <utility>

namespace Luminumbra::Client::App {
std::size_t UiInputService::Find(InputContextId id) const {
    if (id.value != 0) {
        for (std::size_t index = 0; index < kMaxContexts; ++index) {
            if (m_slots[index].id == id)
                return index;
        }
    }
    return kMaxContexts;
}
InputContextId UiInputService::Register(InputContextPolicy policy) {
    if (m_registered == kMaxContexts || m_nextId == std::numeric_limits<std::uint64_t>::max())
        return {};
    for (auto& slot : m_slots) {
        if (slot.id.value == 0) {
            slot = {{m_nextId++}, policy};
            ++m_registered;
            return slot.id;
        }
    }
    return {};
}
void UiInputService::RemoveFromStack(std::size_t slot) {
    for (std::size_t position = 0; position < m_depth; ++position) {
        if (m_stack[position] == slot) {
            for (std::size_t next = position + 1; next < m_depth; ++next)
                m_stack[next - 1] = m_stack[next];
            --m_depth;
            return;
        }
    }
}
bool UiInputService::Unregister(InputContextId id) {
    const auto slot = Find(id);
    if (slot == kMaxContexts)
        return false;
    const bool was_focused = Focused() == id;
    RemoveFromStack(slot);
    m_slots[slot] = {};
    --m_registered;
    if (was_focused)
        ReleaseHeldInput();
    return true;
}
bool UiInputService::Update(InputContextId id, InputContextPolicy policy) {
    const auto slot = Find(id);
    if (slot == kMaxContexts)
        return false;
    if (m_slots[slot].policy != policy) {
        m_slots[slot].policy = policy;
        if (Focused() == id)
            ReleaseHeldInput();
    }
    return true;
}
bool UiInputService::Focus(InputContextId id) {
    const auto slot = Find(id);
    if (slot == kMaxContexts)
        return false;
    if (Focused() == id)
        return true;
    RemoveFromStack(slot);
    m_stack[m_depth++] = slot;
    ReleaseHeldInput();
    return true;
}
bool UiInputService::Back() {
    if (m_depth <= 1)
        return false;
    --m_depth;
    ReleaseHeldInput();
    return true;
}
bool UiInputService::Unfocus(InputContextId id) {
    const auto slot = Find(id);
    if (slot == kMaxContexts)
        return false;
    const auto depth = m_depth;
    const bool was_focused = Focused() == id;
    RemoveFromStack(slot);
    if (was_focused)
        ReleaseHeldInput();
    return depth != m_depth;
}
InputContextId UiInputService::Focused() const {
    return m_depth == 0 ? InputContextId{} : m_slots[m_stack[m_depth - 1]].id;
}
const InputContextPolicy* UiInputService::ActivePolicy() const {
    return m_depth == 0 ? nullptr : &m_slots[m_stack[m_depth - 1]].policy;
}
InputOwner UiInputService::Owner() const {
    const auto* policy = ActivePolicy();
    if (!m_windowFocused || !policy)
        return InputOwner::Unfocused;
    // Even an accidentally permissive text context cannot feed gameplay.
    return policy->text_entry && policy->owner == InputOwner::Gameplay ? InputOwner::Developer
                                                                       : policy->owner;
}
CursorMode UiInputService::Cursor() const {
    const auto* policy = ActivePolicy();
    return m_windowFocused && policy ? policy->cursor : CursorMode::Visible;
}
bool UiInputService::TextEntry() const {
    const auto* policy = ActivePolicy();
    return m_windowFocused && policy && policy->text_entry;
}
std::size_t UiInputService::RegisteredCount() const {
    return m_registered;
}
void UiInputService::SetWindowFocused(bool focused) {
    if (m_windowFocused != focused) {
        m_windowFocused = focused;
        ReleaseHeldInput();
    }
}
void UiInputService::KeyDown(int key) {
    m_keys.Down(key);
}
void UiInputService::KeyUp(int key) {
    m_keys.Up(key);
}
bool UiInputService::GameplayKeyAllowed(int key) const {
    return Owner() == InputOwner::Gameplay && !KeyQuarantined(key);
}
bool UiInputService::KeyQuarantined(int key) const {
    return m_keys.Blocked(key);
}
void UiInputService::ButtonDown(int button) {
    m_buttons.Down(button);
}
void UiInputService::ButtonUp(int button) {
    m_buttons.Up(button);
}
bool UiInputService::ButtonQuarantined(int button) const {
    return m_buttons.Blocked(button);
}
void UiInputService::ReleaseHeldInput() {
    m_keys.Release();
    m_buttons.Release();
    ++m_revision;
}
UiInputService::KeySet UiInputService::TakeReleasedKeys() {
    return std::exchange(m_keys.released, {});
}
UiInputService::ButtonSet UiInputService::TakeReleasedButtons() {
    return std::exchange(m_buttons.released, {});
}
void UiInputService::SetSettings(Input::UiInputSettings settings) {
    const auto clamp = [](float value, float low, float high, float fallback) {
        return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
    };
    settings.sensitivity = clamp(settings.sensitivity, 0.01f, 1.0f, 0.025f);
    settings.ui_scale = clamp(settings.ui_scale, 0.5f, 2.5f, 1.0f);
    settings.text_scale = clamp(settings.text_scale, 0.85f, 1.5f, 1.0f);
    for (auto* scale : {&settings.dpi_x, &settings.dpi_y})
        if (!std::isfinite(*scale) || *scale <= 0)
            *scale = 1.0f;
    m_settings = settings;
}
const Input::UiInputSettings& UiInputService::Settings() const {
    return m_settings;
}
std::uint64_t UiInputService::Revision() const {
    return m_revision;
}
ScopedInputContext::ScopedInputContext(UiInputService& service, InputContextPolicy policy)
    : m_service(service)
    , m_id(service.Register(policy)) {}
ScopedInputContext::~ScopedInputContext() {
    m_service.Unregister(m_id);
}
InputContextId ScopedInputContext::Id() const {
    return m_id;
}
} // namespace Luminumbra::Client::App
