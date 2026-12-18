#pragma once

#include "input/UiInputSettings.h"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Client::App {
enum class InputOwner {
    Gameplay,
    Developer,
    PhotoTools,
    RmlUi,
    Unfocused
};
enum class CursorMode {
    Visible,
    Captured
};
struct InputContextPolicy {
    InputOwner owner = InputOwner::Developer;
    CursorMode cursor = CursorMode::Visible;
    bool text_entry = false;
    bool operator==(const InputContextPolicy&) const = default;
};
struct InputContextId {
    // IDs belong to the service that registered them; zero denotes refusal/absence.
    std::uint64_t value = 0;
    bool operator==(const InputContextId&) const = default;
};

// Main-thread service. No window, renderer or game dependencies.
class UiInputService {
public:
    // Fixed storage bounds context operations and key tracking without allocations.
    static constexpr std::size_t kMaxContexts = 32;
    static constexpr std::size_t kKeyCount = 512;
    static constexpr std::size_t kButtonCount = 8;
    using ButtonSet = std::bitset<kButtonCount>;
    using KeySet = std::bitset<kKeyCount>;

    UiInputService() = default;
    UiInputService(const UiInputService&) = delete;
    UiInputService& operator=(const UiInputService&) = delete;
    InputContextId Register(InputContextPolicy policy);
    bool Unregister(InputContextId id);
    bool Update(InputContextId id, InputContextPolicy policy);
    // Focus promotes an existing entry, so repeated activation never duplicates it.
    bool Focus(InputContextId id);
    bool Unfocus(InputContextId id);
    // Back retains the root entry and restores the preceding live context.
    bool Back();
    InputContextId Focused() const;
    InputOwner Owner() const;
    CursorMode Cursor() const;
    bool TextEntry() const;
    std::size_t RegisteredCount() const;
    void SetWindowFocused(bool focused);
    void KeyDown(int key);
    void KeyUp(int key);
    bool KeyQuarantined(int key) const;
    bool GameplayKeyAllowed(int key) const;
    void ButtonDown(int button);
    void ButtonUp(int button);
    bool ButtonQuarantined(int button) const;
    void SetSettings(Input::UiInputSettings settings);
    const Input::UiInputSettings& Settings() const;
    // Hosts clear queued actions on Revision changes; synthetic releases are also available.
    void ReleaseHeldInput();
    KeySet TakeReleasedKeys();
    ButtonSet TakeReleasedButtons();
    std::uint64_t Revision() const;

private:
    struct Slot {
        InputContextId id;
        InputContextPolicy policy;
    };
    std::size_t Find(InputContextId id) const;
    void RemoveFromStack(std::size_t slot);
    const InputContextPolicy* ActivePolicy() const;
    std::array<Slot, kMaxContexts> m_slots{};
    std::array<std::size_t, kMaxContexts> m_stack{};
    std::size_t m_depth = 0;
    std::size_t m_registered = 0;
    std::uint64_t m_nextId = 1;
    std::uint64_t m_revision = 0;
    bool m_windowFocused = true;
    // Physical state survives a synthetic release. Only a physical up re-arms
    // the control, even if several ownership changes occur before the next poll.
    template<std::size_t Count>
    struct Controls {
        std::bitset<Count> held, quarantined, released;
        static bool Valid(int code) {
            return code >= 0 && static_cast<std::size_t>(code) < Count;
        }
        void Down(int code) {
            if (Valid(code))
                held.set(static_cast<std::size_t>(code));
        }
        void Up(int code) {
            if (Valid(code)) {
                held.reset(static_cast<std::size_t>(code));
                quarantined.reset(static_cast<std::size_t>(code));
            }
        }
        bool Blocked(int code) const {
            return !Valid(code) || quarantined.test(static_cast<std::size_t>(code));
        }
        void Release() {
            released |= held & ~quarantined;
            quarantined |= held;
        }
    };
    Controls<kKeyCount> m_keys;
    Controls<kButtonCount> m_buttons;
    Input::UiInputSettings m_settings;
};

// The service must outlive its scoped registrations. Destruction removes even a
// covered context from navigation; IDs are never reused within a service lifetime.
class ScopedInputContext {
public:
    ScopedInputContext(UiInputService& service, InputContextPolicy policy);
    ~ScopedInputContext();
    ScopedInputContext(const ScopedInputContext&) = delete;
    ScopedInputContext& operator=(const ScopedInputContext&) = delete;
    InputContextId Id() const;

private:
    UiInputService& m_service;
    InputContextId m_id;
};
} // namespace Luminumbra::Client::App
