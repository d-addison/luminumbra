#pragma once

#include "luminumbra_common/core/HudSettings.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Layout of the in-game display. The game declares its elements; the engine places them from
// that declaration and the player's saved changes. This header has no RmlUi or ImGui dependency.
namespace Luminumbra::Client::UI {

using luminumbra::core::HudAnchor;
using luminumbra::core::HudPlacement;
using luminumbra::core::HudSettings;

inline constexpr const char* kHudDocument = "hud.rml";
inline constexpr const char* kHudLayoutDocument = "hud_layout.rml";
// The smallest text of the in-game display never shrinks below this, unless the interface and
// text sizes alone already make it smaller.
inline constexpr float kMinHudTextPx = 12.0f;
inline constexpr float kMinEssentialOpacity = 0.7f;

struct HudSize {
    float width = 0.0f;
    float height = 0.0f;
};

struct HudElement {
    std::string id; // Element id in the HUD document, or a developer overlay id.
    std::string name;
    HudAnchor anchor;
    HudSize size; // Expected size in dp, used until the element has been measured.
    float min_scale = HudSettings::kMinScale;
    float max_scale = HudSettings::kMaxScale;
    bool essential = false; // Can be moved and resized, never hidden.
    // Optional: an existing switch that owns visibility instead of the saved layout.
    std::function<bool()> shown = {};
    std::function<void(bool)> show = {};
};

class HudElements {
public:
    bool Register(HudElement e) {
        const auto side = [](int v) {
            return v >= -1 && v <= 1;
        };
        const auto positive = [](float v) {
            return std::isfinite(v) && v > 0.0f;
        };
        if (e.id.empty() || e.id.size() > HudSettings::kIdLimit || e.name.empty() || Find(e.id) ||
            !side(e.anchor.horizontal) || !side(e.anchor.vertical) || !std::isfinite(e.anchor.x) ||
            !std::isfinite(e.anchor.y) || !positive(e.size.width) || !positive(e.size.height) ||
            !positive(e.min_scale) || !std::isfinite(e.max_scale) || e.max_scale < e.min_scale)
            return false;
        m_elements.push_back(std::move(e));
        return true;
    }

    bool BindVisibility(std::string_view id,
                        std::function<bool()> shown,
                        std::function<void(bool)> show) {
        for (auto& e : m_elements) {
            if (e.id != id || e.essential)
                continue;
            e.shown = std::move(shown);
            e.show = std::move(show);
            return true;
        }
        return false;
    }

    const HudElement* Find(std::string_view id) const {
        const auto it = std::find_if(
            m_elements.begin(), m_elements.end(), [&](const HudElement& e) { return e.id == id; });
        return it == m_elements.end() ? nullptr : &*it;
    }

    const std::vector<HudElement>& List() const {
        return m_elements;
    }

    void Clear() {
        m_elements.clear();
    }

private:
    std::vector<HudElement> m_elements;
};

// Screen size and the interface density before the HUD's own size setting. text_px is the
// smallest text of the drawn element at 100% size.
struct HudView {
    float width = 0.0f;
    float height = 0.0f;
    float density = 1.0f;
    float text_px = 14.0f;
};

struct HudBox {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float display_scale = 1.0f; // Whole display.
    float scale = 1.0f;         // This element, on top of display_scale.
    float min_scale = 1.0f;     // Smallest readable size of this element right now.
    float opacity = 1.0f;
    bool visible = true;
};

inline HudPlacement PlacementOf(const HudSettings& settings, const std::string& id) {
    const auto it = settings.elements.find(id);
    return it == settings.elements.end() ? HudPlacement{} : it->second;
}

// Shrinking stops where the smallest text would become unreadable, but never enlarges text that
// the player's interface and text sizes already made smaller.
inline float MinReadableScale(float text_px) {
    return text_px > 0.0f ? std::min(1.0f, kMinHudTextPx / text_px) : 1.0f;
}

inline float DisplayScale(const HudSettings& settings, float text_px) {
    return std::max(std::clamp(settings.scale, HudSettings::kMinScale, HudSettings::kMaxScale),
                    MinReadableScale(text_px));
}

inline float MinOpacity(const HudElement& element) {
    return element.essential ? kMinEssentialOpacity : HudSettings::kMinOpacity;
}

inline HudBox ResolveHud(const HudElement& element,
                         const HudSettings& settings,
                         const HudView& view,
                         HudSize size) {
    const auto placement = PlacementOf(settings, element.id);
    const auto anchor = placement.anchor.value_or(element.anchor);
    HudBox box;
    box.display_scale = DisplayScale(settings, view.text_px);
    box.min_scale = std::clamp(MinReadableScale(view.text_px) / box.display_scale,
                               element.min_scale,
                               std::max(element.min_scale, std::min(1.0f, element.max_scale)));
    box.scale =
        std::clamp(placement.scale, box.min_scale, std::max(box.min_scale, element.max_scale));
    box.opacity = std::clamp(placement.opacity, MinOpacity(element), 1.0f);
    box.visible = element.essential || (element.shown ? element.shown() : placement.visible);
    const float unit = view.density * box.display_scale;
    box.width = size.width * unit * box.scale;
    box.height = size.height * unit * box.scale;
    const auto place = [unit](int side, float offset, float extent, float screen) {
        const float raw = side < 0   ? offset * unit
                          : side > 0 ? screen - extent - offset * unit
                                     : (screen - extent) * 0.5f + offset * unit;
        return std::clamp(raw, 0.0f, std::max(0.0f, screen - extent));
    };
    box.x = place(anchor.horizontal, anchor.x, box.width, view.width);
    box.y = place(anchor.vertical, anchor.y, box.height, view.height);
    return box;
}

// Moves an element's top-left corner to (x, y) and stores it relative to the nearest edge or
// centre, so the place survives a change of resolution.
inline void MoveHud(const HudElement& element,
                    HudSettings& settings,
                    const HudView& view,
                    HudSize size,
                    float x,
                    float y) {
    if (!std::isfinite(x) || !std::isfinite(y))
        return;
    const auto box = ResolveHud(element, settings, view, size);
    const float unit = view.density * box.display_scale;
    if (!(unit > 0.0f) || view.width < 1.0f || view.height < 1.0f)
        return;
    HudAnchor anchor;
    const auto store = [unit](float at, float extent, float screen, int& side, float& offset) {
        at = std::clamp(at, 0.0f, std::max(0.0f, screen - extent));
        const float centre = (at + extent * 0.5f) / screen;
        side = centre < 1.0f / 3.0f ? -1 : centre > 2.0f / 3.0f ? 1 : 0;
        offset = (side < 0   ? at
                  : side > 0 ? screen - extent - at
                             : at - (screen - extent) * 0.5f) /
                 unit;
    };
    store(x, box.width, view.width, anchor.horizontal, anchor.x);
    store(y, box.height, view.height, anchor.vertical, anchor.y);
    settings.elements[element.id].anchor = anchor;
}

inline void ShowHud(const HudElement& element, HudSettings& settings, bool visible) {
    if (element.essential)
        return;
    if (element.show)
        element.show(visible);
    else
        settings.elements[element.id].visible = visible;
}

inline void ResetHud(const HudElement& element, HudSettings& settings) {
    settings.elements.erase(element.id);
    if (element.show)
        element.show(true);
}

inline void ResetHud(const HudElements& elements, HudSettings& settings) {
    settings = {};
    for (const auto& element : elements.List())
        ResetHud(element, settings);
}

// The edit panel sits on one side; it changes side only when that uncovers more of the element.
inline bool
PanelOnRight(bool on_right, const HudBox& box, float screen, float panel, float margin) {
    const auto covered = [&](float left) {
        return std::max(0.0f, std::min(box.x + box.width, left + panel) - std::max(box.x, left));
    };
    const float left = covered(margin), right = covered(screen - margin - panel);
    return on_right ? !(right > left) : left > right;
}

} // namespace Luminumbra::Client::UI
