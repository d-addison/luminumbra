#include "ContainerPage.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/StringUtilities.h>

namespace Luminumbra::Client::UI {
namespace {

void Write(Rml::ElementDocument& page, const std::string& id, const std::string& text) {
    if (auto* element = page.GetElementById(id)) {
        element->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
        element->SetClass("hidden", text.empty());
    }
}

void Enable(Rml::ElementDocument& page, const std::string& id, bool enabled) {
    auto* element = page.GetElementById(id);
    if (!element)
        return;
    if (enabled)
        element->RemoveAttribute("disabled");
    else
        element->SetAttribute("disabled", "");
}

} // namespace

void DrawContainer(Rml::ElementDocument& page, const ContainerView& view) {
    Write(page, "container_title", view.title);
    for (std::size_t i = 0; i < ContainerView::kMaxRows; ++i) {
        const std::string id = "container_slot_" + std::to_string(i);
        const auto row = i < view.rows.size() ? view.rows[i] : ContainerView::Row{};
        if (auto* element = page.GetElementById(id)) {
            element->SetClass("hidden", i >= view.rows.size());
            element->SetClass("container-empty", row.name.empty());
        }
        Write(page, id + "_name", row.name.empty() ? "Empty" : row.name);
        Write(page, id + "_count", row.name.empty() ? "" : "x" + std::to_string(row.count));
        Enable(page, id + "_take", row.can_take);
    }
    Write(page, "container_load", view.load);
    Write(page, "container_held", view.held);
    Write(page, "container_notice", view.notice);
    Enable(page, "container_store", view.can_store);
}

} // namespace Luminumbra::Client::UI
