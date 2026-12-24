#include "PlayTogetherPage.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cmath>

namespace Luminumbra::Client::UI {
namespace {

void Show(Rml::ElementDocument& page, const std::string& id, bool shown) {
    if (auto* element = page.GetElementById(id))
        element->SetClass("hidden", !shown);
}

void Write(Rml::ElementDocument& page, const std::string& id, const std::string& text) {
    if (auto* element = page.GetElementById(id))
        element->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
    Show(page, id, !text.empty());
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

void DrawRows(Rml::ElementDocument& page,
              const std::string& prefix,
              std::size_t capacity,
              const std::vector<PlayTogetherView::Row>& rows,
              bool busy) {
    for (std::size_t i = 0; i < capacity; ++i) {
        const std::string id = prefix + std::to_string(i);
        Show(page, id, i < rows.size());
        const PlayTogetherView::Row row = i < rows.size() ? rows[i] : PlayTogetherView::Row{};
        Write(page, id + "_name", row.name);
        Write(page, id + "_detail", row.detail);
        Enable(page, id + "_go", row.enabled && !busy);
    }
}

} // namespace

void DrawPlayTogether(Rml::ElementDocument& page, const PlayTogetherView& view) {
    Show(page, "together_status", view.busy || !view.activity.empty() || !view.notice.empty());
    Write(page, "together_activity", view.activity);
    Write(page, "together_notice", view.notice);
    Show(page, "together_progress", view.progress.has_value());
    if (auto* bar = page.GetElementById("together_progress_bar")) {
        const float part = std::clamp(view.progress.value_or(0.0f), 0.0f, 1.0f);
        bar->SetProperty("width", std::to_string(std::lround(part * 100.0f)) + "%");
    }
    Show(page, "together_as_new", view.can_join_as_new);
    Show(page, "together_cancel", view.busy);
    for (const char* id : {"together_join_address", "together_host", "together_refresh"})
        Enable(page, id, !view.busy);
    Write(page, "together_servers_note", view.servers_note);
    DrawRows(page, "together_server_", kTogetherServerRows, view.servers, view.busy);
    Write(page, "together_hosted_note", view.hosted_note);
    DrawRows(page, "together_hosted_", kTogetherHostedRows, view.hosted, view.busy);
    Write(page, "together_own_note", view.own_note);
    DrawRows(page, "together_own_", kTogetherOwnRows, view.own, view.busy);
}

std::string ReadPlayTogetherField(Rml::ElementDocument& page, const std::string& id) {
    auto* control = dynamic_cast<Rml::ElementFormControl*>(page.GetElementById(id));
    return control ? control->GetValue() : std::string{};
}

} // namespace Luminumbra::Client::UI
