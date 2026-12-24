#pragma once

#include "core/DeveloperBindingSetting.h"
#include "core/DeveloperPanelLayout.h"
#include "ui/core/Parameter.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::Debug {
using luminumbra::core::DeveloperPanelLayout;

struct KeyChord {
    int key = -1;
    int mods = 0;
    bool operator==(const KeyChord&) const = default;
};
std::optional<KeyChord> ParseKeyChord(const std::string& text);
std::string FormatKeyChord(std::optional<KeyChord> chord);
bool IsModifierKey(int key);
bool ValidChord(KeyChord chord);

enum BindingScope : unsigned {
    Global = 1,
    Gameplay = 2,
    FreeCamera = 4
};
struct BindingDef {
    std::string id;
    std::optional<KeyChord> default_binding;
    unsigned scopes = Global | Gameplay | FreeCamera;
};

// Both registries use this one authority. Reserved gameplay bindings are read-only.
class DeveloperBindings {
public:
    bool Register(BindingDef def);
    void Reserve(KeyChord chord, unsigned scopes, std::string reason);
    bool Rebind(const std::string& id, std::optional<KeyChord> chord, std::string& error);
    std::optional<KeyChord> Get(const std::string& id) const;
    bool Contains(const std::string& id) const;
    std::vector<BindingDef> List() const;
    std::optional<std::string> Match(KeyChord chord, int action, unsigned scope) const;
    void RestoreDefaults();
    // Startup overlay: clear recognized saved actions, then apply in registration order.
    // Unknown records remain untouched in the caller's bounded settings map.
    void ApplySaved(const std::map<std::string, luminumbra::core::DeveloperBindingSetting>& saved);
    void Validate();
    void Seal();
    std::function<void()> changed;
    std::function<void(const std::string&)> conflict_reported;
    std::function<std::string(KeyChord, unsigned)> external_conflict;

private:
    friend class DeveloperWidgetRegistry;
    bool ResolveConflicts();
    void BeginDraw();
    void EndDraw(bool apply);
    std::optional<KeyChord> EffectiveBinding(const std::string& id) const;
    bool m_sealed = false;
    bool m_drawing = false;
    std::vector<std::pair<std::string, std::optional<KeyChord>>> m_pending;
    struct Entry {
        BindingDef def;
        std::optional<KeyChord> chord;
    };
    struct Reservation {
        KeyChord chord;
        unsigned scopes;
        std::string reason;
    };
    std::vector<Entry> m_entries;
    std::vector<Reservation> m_reserved;
};

struct Availability {
    bool available = true;
    std::string reason;
};
struct DeveloperFrameAdapter;
using AvailabilityFn = std::function<Availability()>;
using DrawFn = std::function<void(DeveloperFrameAdapter&)>;
enum class Presentation {
    ConsolePanel,
    PassiveOverlay,
    ActionOnly,
    Screen
};
enum class FocusPolicy {
    Interactive,
    Passive
};
struct WidgetDef {
    std::string id;
    std::string title;
    std::string category;
    bool default_visible = false;
    std::optional<KeyChord> default_binding;
    std::string persistence_key;
    Presentation presentation = Presentation::ConsolePanel;
    FocusPolicy focus_policy = FocusPolicy::Interactive;
    AvailabilityFn available = {};
    DrawFn draw = {};
    // External presentations (such as the RmlUi debugger) mirror registry mutations.
    std::function<void(bool)> visibility_changed = {};
    std::string description;
    // Effect bindings belong to this module; they do not toggle panel visibility.
    std::vector<BindingDef> shortcuts;
    std::string icon = "*";
    std::string service;
    std::vector<UI::Parameter> parameters;
    UI::ParameterAccess access;
    // Optional search index for a service whose schema changes with the selected asset.
    std::function<const std::vector<UI::Parameter>*()> current_fields = {};
    // Screen presentation. IDs refer to the document, never to retained DOM pointers.
    std::string document_url;
    std::string first_focus;
    std::string back;
    std::vector<std::string> elements;
    // Set by the host before Initialize. Empty identifies a built-in.
    std::string module = {};
    std::vector<BindingDef> BindingDefinitions() const {
        if (!shortcuts.empty())
            return shortcuts;
        if (presentation == Presentation::ActionOnly || presentation == Presentation::Screen)
            return {};
        return {{id, default_binding}};
    }
};

std::vector<WidgetDef> BuiltinDeveloperWidgets();

class DeveloperWidgetRegistry {
public:
    explicit DeveloperWidgetRegistry(DeveloperBindings& bindings);
    static constexpr std::size_t kModuleQuota = 8;
    static constexpr std::size_t kWidgetLimit = 64;
    bool Register(WidgetDef def);
    bool RegisterForModule(std::string_view module, WidgetDef def);
    // Host thread, between callbacks. A refusal means the module must remain loaded.
    bool UnregisterModule(std::string_view module);
    void Seal();
    void Shutdown();
    const std::vector<WidgetDef>& List() const;
    const WidgetDef* Find(const std::string& id) const;
    bool Visible(const std::string& id) const;
    bool SetVisible(const std::string& id, bool visible);
    bool Toggle(const std::string& id);
    std::optional<DeveloperPanelLayout> Layout(const std::string& id) const;
    bool SetLayout(const std::string& id, DeveloperPanelLayout layout);
    bool Rebind(const std::string& id, std::optional<KeyChord> chord, std::string& error);
    void RestoreDefaults();
    void DrawVisible(DeveloperFrameAdapter& frame, Presentation presentation);
    bool HasInteractivePanel(const std::string& except = {}) const;
    bool CloseTopInteraction();
    void FocusInteraction(const std::string& id);
    std::uint64_t NextInteractionSequence();
    std::uint64_t TopInteractionSequence() const;
    auto& ParameterFilter(const std::string& id) {
        return m_filters[id];
    }
    UI::Edits& History(const std::string& id) {
        return m_edits[id];
    }
    std::function<void()> changed;

private:
    void ReleaseWidget(const WidgetDef& def);
    bool m_releasing = false;
    bool m_notifying = false;
    std::map<std::string, std::array<char, 256>> m_filters;
    std::map<std::string, UI::Edits> m_edits;
    DeveloperBindings& m_bindings;
    std::vector<WidgetDef> m_definitions;
    std::map<std::string, bool> m_visible;
    std::map<std::string, DeveloperPanelLayout> m_layouts;
    std::vector<std::pair<std::string, bool>> m_deferred;
    std::map<std::string, std::uint64_t> m_interactions;
    std::uint64_t m_interactionSequence = 0;
    bool m_sealed = false;
    bool m_drawing = false;
};
} // namespace Luminumbra::Client::Debug
