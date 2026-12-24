// The in-game display layout inside RmlUi: placing hud.rml elements and the Edit display screen.
// The rules (limits, anchors, reset) live in HudLayout.h.
#include "input/UiInputSettings.h"
#include "ui/Rml_UIManager.h"

#include <GLFW/glfw3.h>
#include <RmlUi/Core.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>

namespace Luminumbra::Client {
namespace {

constexpr float kStep = 0.05f;           // Slider step.
constexpr float kNudgeDp = 8.0f;         // One arrow press while an element is picked up.
constexpr float kSmallestTextDp = 14.0f; // The 0.875rem notes in pages.rcss.

class HudListener final : public Rml::EventListener {
public:
    explicit HudListener(std::function<void(Rml::Event&)> callback)
        : m_callback(std::move(callback)) {}
    void ProcessEvent(Rml::Event& event) override {
        m_callback(event);
    }
    void OnDetach(Rml::Element*) override {
        delete this;
    }

private:
    std::function<void(Rml::Event&)> m_callback;
};

std::string Px(float value) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1fpx", static_cast<double>(value));
    return text;
}

std::string Number(float value) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.3f", static_cast<double>(value));
    return text;
}

std::string Percent(float value) {
    return std::to_string(std::lround(value * 100.0f)) + "%";
}

void SetText(Rml::ElementDocument* document, const std::string& id, const std::string& text) {
    if (auto* element = document->GetElementById(id); element && element->GetInnerRML() != text)
        element->SetInnerRML(text);
}

void SetSlider(Rml::ElementDocument* document, const char* id, float low, float high, float value) {
    auto* slider = dynamic_cast<Rml::ElementFormControl*>(document->GetElementById(id));
    if (!slider)
        return;
    // Keep the stops on whole steps when readability raises the lower end.
    low = std::min(std::ceil(low / kStep - 0.01f) * kStep, high);
    for (const auto& [name, limit] : {std::pair{"min", Number(low)}, {"max", Number(high)}}) {
        if (slider->GetAttribute<Rml::String>(name, "") != limit)
            slider->SetAttribute(name, limit);
    }
    value = std::clamp(value, low, high);
    if (std::abs(Rml::FromString<float>(slider->GetValue(), -1.0f) - value) > 0.001f)
        slider->SetValue(Number(value));
}

} // namespace

luminumbra::core::HudSettings& RmlUiManager::HudState() {
    return m_settingsBridge.hud ? *m_settingsBridge.hud : m_hudDefaults;
}

void RmlUiManager::UpdateDensity(int width, int height) {
    const Input::UiInputSettings settings{
        .ui_scale = m_settingsBridge.GetUiScale ? m_settingsBridge.GetUiScale() : 1.0f};
    m_interfaceDensity = settings.Density(width, height);
    // Only the in-game display follows its own size; menus keep the interface density.
    const float density =
        m_activeDocument == UI::kHudDocument
            ? m_interfaceDensity * UI::DisplayScale(HudState(), HudViewport({}).text_px)
            : m_interfaceDensity;
    if (m_density != density) {
        m_density = density;
        m_context->SetDensityIndependentPixelRatio(m_density);
    }
}

UI::HudView RmlUiManager::HudViewport(const std::string& id) const {
    const float text_scale = m_settingsBridge.GetTextScale ? m_settingsBridge.GetTextScale() : 1.0f;
    UI::HudView view{static_cast<float>(m_lastWidth),
                     static_cast<float>(m_lastHeight),
                     m_interfaceDensity,
                     kSmallestTextDp * m_interfaceDensity * text_scale};
    if (const auto it = m_hudOverlayText.find(id); it != m_hudOverlayText.end())
        view.text_px = it->second;
    return view;
}

UI::HudSize RmlUiManager::HudElementSize(const UI::HudElement& element) const {
    const auto it = m_hudSizes.find(element.id);
    return it == m_hudSizes.end() ? element.size : it->second;
}

UI::HudBox RmlUiManager::HudBoxOf(const UI::HudElement& element) {
    return UI::ResolveHud(element, HudState(), HudViewport(element.id), HudElementSize(element));
}

std::optional<UI::HudBox> RmlUiManager::HudOverlay(const std::string& id, float text_px) {
    const auto* element = m_documents.Hud().Find(id);
    if (!element || m_interfaceDensity <= 0.0f)
        return std::nullopt;
    m_hudOverlayText[id] = text_px;
    auto box = HudBoxOf(*element);
    // The edit screen shows a labelled box instead, so the overlay never covers its panel.
    box.visible = box.visible && m_activeDocument != UI::kHudLayoutDocument;
    return box;
}

void RmlUiManager::MeasureHudOverlay(const std::string& id,
                                     const UI::HudBox& box,
                                     float width,
                                     float height) {
    const float unit = m_interfaceDensity * box.display_scale * box.scale;
    if (unit > 0.0f && width > 1.0f && height > 1.0f)
        m_hudSizes[id] = {width / unit, height / unit};
}

bool RmlUiManager::UpdateHudLayout() {
    auto* document = m_context->GetDocument(m_activeBodyId);
    if (!document || m_density <= 0.0f)
        return false;
    if (m_activeDocument == UI::kHudLayoutDocument) {
        RefreshHudEditor(document);
        return true;
    }
    if (m_activeDocument != UI::kHudDocument)
        return false;
    bool changed = false;
    for (const auto& element : m_documents.Hud().List()) {
        auto* target = document->GetElementById(element.id);
        if (!target)
            continue;
        // "hidden" belongs to the game (nothing to show now); this class is the player's choice.
        const float width = target->GetOffsetWidth(), height = target->GetOffsetHeight();
        if (width > 0.0f && height > 0.0f)
            m_hudSizes[element.id] = {width / m_density, height / m_density};
        const auto box = HudBoxOf(element);
        changed |= target->IsClassSet("hud-off") == box.visible;
        target->SetClass("hud-off", !box.visible);
        changed |= PlaceHudElement(target, box, false);
    }
    return changed;
}

bool RmlUiManager::PlaceHudElement(Rml::Element* target, const UI::HudBox& box, bool sized) {
    const auto style = Px(box.x) + Px(box.y) + Px(box.width) + Px(box.height) + Number(box.scale) +
                       Number(box.opacity);
    auto& applied = m_hudStyles[target->GetId()];
    if (applied == style)
        return false;
    applied = style;
    target->SetProperty("left", Px(box.x));
    target->SetProperty("top", Px(box.y));
    target->SetProperty("right", "auto");
    target->SetProperty("bottom", "auto");
    target->SetProperty("opacity", Number(box.opacity));
    if (sized) {
        target->SetProperty("width", Px(box.width));
        target->SetProperty("height", Px(box.height));
    } else if (box.scale == 1.0f) {
        target->RemoveProperty("transform");
    } else {
        target->SetProperty("transform-origin", "left top");
        target->SetProperty("transform", "scale(" + Number(box.scale) + ")");
    }
    return true;
}

void RmlUiManager::BindHudEditor(Rml::ElementDocument* document) {
    m_hudGrabbed = m_hudDragging = false;
    auto* boxes = document->GetElementById("hud_boxes");
    auto* rows = document->GetElementById("hud_rows");
    if (m_activeDocument != UI::kHudLayoutDocument || !boxes || !rows)
        return;
    const auto& elements = m_documents.Hud().List();
    if (!m_documents.Hud().Find(m_hudSelected))
        m_hudSelected = elements.empty() ? "" : elements.front().id;
    std::string box_rml, row_rml;
    for (const auto& element : elements) {
        const auto id = Rml::StringUtilities::EncodeRml(element.id);
        const auto name = Rml::StringUtilities::EncodeRml(element.name);
        box_rml +=
            "<div class=\"hud-box\" id=\"hud_box_" + id + "\"><span>" + name + "</span></div>";
        row_rml += "<button class=\"hud-row\" id=\"hud_row_" + id +
                   "\"><span class=\"hud-row-name\">" + name +
                   "</span><span class=\"hud-row-state\" id=\"hud_state_" + id +
                   "\"></span></button>";
    }
    boxes->SetInnerRML(box_rml);
    rows->SetInnerRML(row_rml);

    for (const auto& element : elements) {
        const auto id = element.id;
        AddClickSoundListener(document->GetElementById("hud_row_" + id), [this, id](Rml::Event&) {
            m_hudSelected = id;
            m_hudGrabbed = false;
        });
        auto* box = document->GetElementById("hud_box_" + id);
        const auto mouse = [](Rml::Event& event) {
            return std::pair{event.GetParameter<float>("mouse_x", 0.0f),
                             event.GetParameter<float>("mouse_y", 0.0f)};
        };
        box->AddEventListener("mousedown", new HudListener([this, id, mouse](Rml::Event& event) {
                                  const auto* target = m_documents.Hud().Find(id);
                                  if (!target || event.GetParameter<int>("button", 0) != 0)
                                      return;
                                  m_hudSelected = id;
                                  m_hudGrabbed = false;
                                  m_hudDragging = true;
                                  const auto place = HudBoxOf(*target);
                                  const auto [x, y] = mouse(event);
                                  m_hudDragOffset = {x - place.x, y - place.y};
                              }));
        box->AddEventListener(
            "drag", new HudListener([this, id, mouse](Rml::Event& event) {
                const auto [x, y] = mouse(event);
                if (m_hudDragging)
                    MoveHudElement(id, x - m_hudDragOffset.first, y - m_hudDragOffset.second);
            }));
        for (const char* end : {"dragend", "mouseup"})
            box->AddEventListener(end,
                                  new HudListener([this](Rml::Event&) { m_hudDragging = false; }));
    }

    const auto slider = [&](const char* id, std::function<void(float)> apply) {
        auto* control = document->GetElementById(id);
        if (!control)
            return;
        control->AddEventListener(
            "change", new HudListener([this, apply = std::move(apply)](Rml::Event& event) {
                auto* source = dynamic_cast<Rml::ElementFormControl*>(event.GetCurrentElement());
                if (m_syncing || !source)
                    return;
                const float value = Rml::FromString<float>(source->GetValue(), -1.0f);
                if (std::isfinite(value) && value > 0.0f)
                    apply(value);
            }));
    };
    slider("hud_scale", [this](float value) { HudState().scale = value; });
    slider("hud_size", [this](float value) {
        if (!m_hudSelected.empty())
            HudState().elements[m_hudSelected].scale = value;
    });
    slider("hud_opacity", [this](float value) {
        if (!m_hudSelected.empty())
            HudState().elements[m_hudSelected].opacity = value;
    });
    AddClickSoundListener(document->GetElementById("hud_visible"), [this](Rml::Event&) {
        if (const auto* element = m_documents.Hud().Find(m_hudSelected))
            UI::ShowHud(*element, HudState(), !HudBoxOf(*element).visible);
    });
    AddClickSoundListener(document->GetElementById("hud_reset"), [this](Rml::Event&) {
        if (const auto* element = m_documents.Hud().Find(m_hudSelected))
            UI::ResetHud(*element, HudState());
    });
    AddClickSoundListener(document->GetElementById("hud_reset_all"),
                          [this](Rml::Event&) { UI::ResetHud(m_documents.Hud(), HudState()); });
    RefreshHudEditor(document);
}

void RmlUiManager::MoveHudElement(const std::string& id, float x, float y) {
    if (const auto* element = m_documents.Hud().Find(id))
        UI::MoveHud(*element, HudState(), HudViewport(id), HudElementSize(*element), x, y);
}

bool RmlUiManager::HudEditorKey(int key, int action) {
    if (m_activeDocument != UI::kHudLayoutDocument || action == GLFW_RELEASE)
        return false;
    constexpr std::string_view prefix = "hud_row_";
    const auto* focused = m_context->GetFocusElement();
    const std::string focus = focused ? focused->GetId() : "";
    if (!focus.starts_with(prefix)) {
        m_hudGrabbed = false;
        return false;
    }
    const auto id = focus.substr(prefix.size());
    if (key == GLFW_KEY_ENTER) {
        if (action == GLFW_PRESS) {
            // The first press selects, so moving on to the sliders keeps the selection.
            m_hudGrabbed = id == m_hudSelected && !m_hudGrabbed;
            m_hudSelected = id;
        }
        return true;
    }
    const auto* element = m_documents.Hud().Find(m_hudSelected);
    if (!m_hudGrabbed || !element)
        return false;
    const int dx = (key == GLFW_KEY_RIGHT) - (key == GLFW_KEY_LEFT);
    const int dy = (key == GLFW_KEY_DOWN) - (key == GLFW_KEY_UP);
    if (!dx && !dy) {
        m_hudGrabbed = false; // Tab and other keys put the element down and act as usual.
        return false;
    }
    const auto box = HudBoxOf(*element);
    const float step = kNudgeDp * m_interfaceDensity;
    MoveHudElement(m_hudSelected,
                   box.x + static_cast<float>(dx) * step,
                   box.y + static_cast<float>(dy) * step);
    return true;
}

void RmlUiManager::RefreshHudEditor(Rml::ElementDocument* document) {
    const auto& state = HudState();
    m_syncing = true;
    for (const auto& element : m_documents.Hud().List()) {
        const auto box = HudBoxOf(element);
        const bool selected = element.id == m_hudSelected;
        if (auto* target = document->GetElementById("hud_box_" + element.id)) {
            PlaceHudElement(target, box, true);
            target->SetClass("selected", selected);
            target->SetClass("grabbed", selected && m_hudGrabbed);
            target->SetClass("off", !box.visible);
        }
        if (auto* row = document->GetElementById("hud_row_" + element.id)) {
            row->SetClass("selected", selected);
            row->SetClass("grabbed", selected && m_hudGrabbed);
        }
        SetText(document,
                "hud_state_" + element.id,
                selected && m_hudGrabbed ? "Moving"
                : element.essential      ? "Always shown"
                : box.visible            ? "Shown"
                                         : "Hidden");
        if (!selected)
            continue;
        SetText(document, "hud_selected", Rml::StringUtilities::EncodeRml(element.name));
        SetText(document, "hud_size_value", Percent(box.scale));
        SetText(document, "hud_opacity_value", Percent(box.opacity));
        SetSlider(document,
                  "hud_size",
                  box.min_scale,
                  std::max(box.min_scale, std::min(element.max_scale, state.kMaxScale)),
                  box.scale);
        SetSlider(document, "hud_opacity", UI::MinOpacity(element), 1.0f, box.opacity);
        if (auto* button = document->GetElementById("hud_visible")) {
            if (element.essential != button->HasAttribute("disabled")) {
                if (element.essential)
                    button->SetAttribute("disabled", "");
                else
                    button->RemoveAttribute("disabled");
            }
            SetText(document,
                    "hud_visible",
                    element.essential ? "Always shown"
                    : box.visible     ? "Hide"
                                      : "Show");
        }
        // Uncover the selected element, but never move the panel under a pressed mouse button.
        auto* panel = document->GetElementById("hud_panel");
        const bool pressed =
            m_window && glfwGetMouseButton(m_window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
        if (panel && !pressed && !m_hudDragging)
            panel->SetClass("right",
                            UI::PanelOnRight(panel->IsClassSet("right"),
                                             box,
                                             static_cast<float>(m_lastWidth),
                                             panel->GetOffsetWidth(),
                                             24.0f * m_density));
    }
    const float text_px = HudViewport({}).text_px;
    const float scale = UI::DisplayScale(state, text_px);
    SetText(document, "hud_scale_value", Percent(scale));
    SetSlider(document,
              "hud_scale",
              std::max(state.kMinScale, UI::MinReadableScale(text_px)),
              state.kMaxScale,
              scale);
    m_syncing = false;
}

} // namespace Luminumbra::Client
