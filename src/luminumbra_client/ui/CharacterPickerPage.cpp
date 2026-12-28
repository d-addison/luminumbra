#include "ui/CharacterPickerPage.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <utility>

namespace Luminumbra::Client::UI {
namespace {

class Listener final : public Rml::EventListener {
public:
    explicit Listener(std::function<void(Rml::Event&)> run)
        : m_run(std::move(run)) {}
    void ProcessEvent(Rml::Event& event) override {
        m_run(event);
    }
    void OnDetach(Rml::Element*) override {
        delete this;
    }

private:
    std::function<void(Rml::Event&)> m_run;
};

} // namespace

CharacterKey CharacterKeyOf(int rml_key_identifier) {
    switch (rml_key_identifier) {
        case Rml::Input::KI_LEFT:
            return CharacterKey::Left;
        case Rml::Input::KI_RIGHT:
            return CharacterKey::Right;
        default:
            return CharacterKey::Other;
    }
}

void DrawCharacter(Rml::ElementDocument& page, const CharacterPicker& picker) {
    if (auto* group = page.GetElementById("character_group"))
        group->SetClass("hidden", picker.Count() == 0);
    for (const char* arrow : {"character_prev", "character_next"})
        if (auto* element = page.GetElementById(arrow))
            element->SetClass("hidden", !picker.HasArrows());
    const CharacterChoice* shown = picker.Shown();
    if (auto* name = page.GetElementById("character_name"))
        name->SetInnerRML(shown ? Rml::StringUtilities::EncodeRml(shown->name) : Rml::String());
    // A portrait can be given to a race from the style sheet: .character-figure[data-race=...].
    if (auto* figure = page.GetElementById("character_figure"))
        figure->SetAttribute("data-race", shown ? shown->id : std::string());
}

void BindCharacter(Rml::ElementDocument& page,
                   const std::shared_ptr<CharacterPicker>& picker,
                   std::function<void()> moved,
                   const std::function<void(float)>& dragged) {
    DrawCharacter(page, *picker);
    // True when the key belongs to the picker, whether or not there was anywhere to go.
    const auto act = [&page, picker, moved = std::move(moved)](CharacterKey key) {
        const CharacterChoice* before = picker->Shown();
        if (!picker->Press(key))
            return false;
        if (picker->Shown() != before) {
            DrawCharacter(page, *picker);
            if (moved)
                moved();
        }
        return true;
    };
    for (const auto& [id, key] : {std::pair{"character_prev", CharacterKey::Left},
                                  {"character_next", CharacterKey::Right}}) {
        if (auto* arrow = page.GetElementById(id))
            arrow->AddEventListener("click", new Listener([act, key](Rml::Event&) { act(key); }));
    }
    // A drag across the figure turns the live picture: the pointer's own steps while a button is
    // held, from the press until the button is let go or the pointer leaves the figure.
    if (auto* figure = page.GetElementById("character_figure"); figure && dragged) {
        const auto held = std::make_shared<std::pair<bool, float>>(false, 0.0f);
        const auto position = [](Rml::Event& event) {
            return static_cast<float>(event.GetParameter<int>("mouse_x", 0));
        };
        figure->AddEventListener("mousedown", new Listener([held, position](Rml::Event& event) {
                                     *held = {true, position(event)};
                                 }));
        figure->AddEventListener("mousemove",
                                 new Listener([held, position, dragged](Rml::Event& event) {
                                     if (!held->first)
                                         return;
                                     const float x = position(event);
                                     dragged(x - held->second);
                                     held->second = x;
                                 }));
        for (const char* end : {"mouseup", "mouseout"})
            figure->AddEventListener(end,
                                     new Listener([held](Rml::Event&) { held->first = false; }));
    }
    // The arrows hold the focus while the page is walked with the keyboard or the pad, so the
    // key arrives from them; a text field is not inside the picker and keeps its own arrows.
    if (auto* row = page.GetElementById("character_picker")) {
        row->AddEventListener("keydown", new Listener([act](Rml::Event& event) {
                                  if (act(CharacterKeyOf(event.GetParameter<int>(
                                          "key_identifier", Rml::Input::KI_UNKNOWN))))
                                      event.StopPropagation();
                              }));
    }
}

} // namespace Luminumbra::Client::UI
