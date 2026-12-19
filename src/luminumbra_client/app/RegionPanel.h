#pragma once

#include "simulation/RegionDiagnostics.h"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <imgui.h>
#include <limits>

namespace Luminumbra::Client::App {

// The widget host owns visibility and focus. Only the page selection is editable.
inline void DrawRegionPanelContents(const simulation::RegionDiagnostics& data, std::size_t& page) {
    page = data.page;
    ImGui::Text(
        "Tick %" PRIu64 "    %zu due    %zu transitions", data.tick, data.due, data.transitions);
    ImGui::Text("%zu active    %zu reduced    %zu frozen", data.active, data.reduced, data.frozen);
    if (data.work_limit == std::numeric_limits<std::uint64_t>::max())
        ImGui::Text("Work %" PRIu64 "    No pressure limit", data.work);
    else
        ImGui::Text("Work %" PRIu64 " / %" PRIu64, data.work, data.work_limit);
    ImGui::Text("Pages   %zu ambient   %zu soil   %zu irrigation",
                data.ambient_pages,
                data.soil_pages,
                data.irrigation_pages);
    ImGui::Text("Storms %zu", data.storms);
    if (data.rejected_anchors || data.rejected_work || data.rejected_capacity)
        ImGui::TextWrapped("Rejected   %u anchors   %u work   %u capacity",
                           data.rejected_anchors,
                           data.rejected_work,
                           data.rejected_capacity);
    if (data.rows.empty()) {
        ImGui::TextDisabled("No regions recorded yet");
        return;
    }
    if (data.page_count > 1) {
        ImGui::BeginDisabled(page == 0);
        if (ImGui::SmallButton("Previous") && page > 0)
            --page;
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Text("%zu / %zu", data.page + 1, data.page_count);
        ImGui::SameLine();
        ImGui::BeginDisabled(page + 1 == data.page_count);
        if (ImGui::SmallButton("Next") && page + 1 < data.page_count)
            ++page;
        ImGui::EndDisabled();
    }
    // Freeze the signed key and header so narrow or docked windows can scroll.
    if (!ImGui::BeginTable("region_rows",
                           9,
                           ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                               ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
                               ImGuiTableFlags_SizingFixedFit))
        return;
    ImGui::TableSetupScrollFreeze(1, 1);
    for (const char* label : {"Region",
                              "State",
                              "Last tick",
                              "Period / phase",
                              "Pressure",
                              "Frozen at",
                              "Foliage",
                              "Water cursor",
                              "Debt (Q32)"})
        ImGui::TableSetupColumn(label);
    ImGui::TableHeadersRow();
    for (const auto& row : data.rows) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text("%d, %d", row.x, row.z);
        ImGui::TableNextColumn();
        using State = simulation::RegionDiagnosticRow::State;
        const bool active = row.state == State::Active;
        const bool reduced = row.state == State::Reduced;
        const auto color = active    ? IM_COL32(47, 179, 135, 255)
                           : reduced ? IM_COL32(234, 170, 61, 255)
                                     : IM_COL32(102, 161, 230, 255);
        const auto pos = ImGui::GetCursorScreenPos();
        const auto height = ImGui::GetTextLineHeight();
        ImGui::GetWindowDrawList()->AddRectFilled(pos, {pos.x + 5, pos.y + height}, color);
        ImGui::Dummy({5, height});
        ImGui::SameLine();
        ImGui::Text("%s%s",
                    active    ? "Active"
                    : reduced ? "Reduced"
                              : "Frozen",
                    row.wake_pending ? " (waking)"
                    : row.due        ? " (due)"
                                     : "");
        ImGui::TableNextColumn();
        ImGui::Text("%" PRIu64, row.last_tick);
        ImGui::TableNextColumn();
        ImGui::Text("2^%u / %u", static_cast<unsigned>(row.shift), row.phase);
        ImGui::TableNextColumn();
        ImGui::Text("%" PRIu64, row.pressure);
        ImGui::TableNextColumn();
        ImGui::Text("%" PRIu64, row.frozen_at);
        ImGui::TableNextColumn();
        if (row.foliage_tick)
            ImGui::Text("%" PRIu64, *row.foliage_tick);
        else
            ImGui::TextDisabled("-");
        ImGui::TableNextColumn();
        ImGui::Text("%" PRIu64, row.water_cursor);
        ImGui::TableNextColumn();
        ImGui::Text("%" PRIu64, row.water_debt);
    }
    ImGui::EndTable();
}

// A timelapse explicitly requesting the panel renders only this read-only window.
// It never opens the console, changes bindings or writes user preferences.
template<class Draw>
void DrawRegionPanelCapture(Draw draw) {
    const auto display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({16, 16});
    ImGui::SetNextWindowSize({std::min(960.0f, display.x - 32), std::min(580.0f, display.y - 32)});
    if (ImGui::Begin("Region ledger",
                     nullptr,
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoCollapse))
        draw();
    ImGui::End();
}
} // namespace Luminumbra::Client::App
