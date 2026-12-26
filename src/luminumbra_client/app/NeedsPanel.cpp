#include "NeedsPanel.h"

#include <RmlUi/Core/Element.h>
#include <algorithm>
#include <vector>

namespace Luminumbra::Client::App {

std::string UpdateNeedsPanel(Rml::Element& panel,
                             NeedsDisplay& display,
                             const std::optional<NeedValues>& values,
                             std::string_view world,
                             double now) {
    if (!values) {
        panel.SetClass("hidden", true);
        return {};
    }
    std::vector<NeedRow> rows;
    std::vector<Rml::Element*> elements;
    for (int i = 0; i < panel.GetNumChildren(); ++i) {
        auto* element = panel.GetChild(i);
        const auto name = element->GetAttribute<Rml::String>("data-need", "");
        const auto need = std::ranges::find(kNeedNames, std::string_view(name));
        if (need == kNeedNames.end())
            continue;
        rows.push_back({static_cast<Need>(need - kNeedNames.begin()),
                        element->GetAttribute<int>("data-low", 0),
                        element->GetAttribute<int>("data-bad", 0),
                        element->GetAttribute<int>("data-drop", 0)});
        elements.push_back(element);
    }
    std::string cue;
    bool any = false;
    const auto& shown = display.Update(rows, *values, world, now);
    for (std::size_t i = 0; i < shown.size(); ++i) {
        const auto& row = shown[i];
        auto& element = *elements[i];
        any |= row.shown;
        element.SetClass("hidden", !row.shown);
        element.SetClass("low", row.level == NeedLevel::Low);
        element.SetClass("bad", row.level == NeedLevel::Bad);
        if (row.shown)
            if (auto* bar = element.QuerySelector(".hud-need-bar"))
                bar->SetProperty("width", std::to_string(row.percent) + "%");
        if (row.worsened && cue.empty())
            cue = element.GetAttribute<Rml::String>("data-cue", "");
    }
    panel.SetClass("hidden", !any);
    return cue;
}

} // namespace Luminumbra::Client::App
