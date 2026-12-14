#include "debug/widgets/DeveloperWidgetUi.h"

#include "debug/widgets/ParameterPanel.h"
#include <algorithm>
#include <imgui.h>
#include <imgui_internal.h>

namespace Luminumbra::Client::Debug {
void ApplyDeveloperTheme() {
    ImGui::StyleColorsDark();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::GetStyle().WindowRounding = 6;
    ImGui::GetStyle().FrameRounding = 3;
    ImGui::GetStyle().Colors[ImGuiCol_WindowBg] = {0.086f, 0.075f, 0.055f, 0.96f};
    ImGui::GetStyle().Colors[ImGuiCol_CheckMark] = {0.79f, 0.66f, 0.42f, 1};
    ImGui::GetStyle().Colors[ImGuiCol_TitleBgActive] = {0.32f, 0.26f, 0.16f, 1};
    auto& style = ImGui::GetStyle();
    style.Colors[ImGuiCol_Button] = {0.37f, 0.30f, 0.19f, 0.92f};
    style.Colors[ImGuiCol_ButtonHovered] = {0.50f, 0.39f, 0.23f, 1.0f};
    style.Colors[ImGuiCol_FrameBg] = {0.23f, 0.20f, 0.17f, 1.0f};
    style.Colors[ImGuiCol_Header] = {0.40f, 0.33f, 0.21f, 1.0f};
}
void PrepareDeveloperPanel(const std::optional<DeveloperPanelLayout>& layout,
                           float width,
                           float height) {
    const auto size = ImGui::GetIO().DisplaySize;
    width = std::min(layout ? layout->width : width, size.x);
    height = std::min(layout ? layout->height : height, size.y);
    if (layout) {
        ImGui::SetNextWindowPos({std::clamp(layout->x, 0.0f, std::max(0.0f, size.x - width)),
                                 std::clamp(layout->y, 0.0f, std::max(0.0f, size.y - height))},
                                ImGuiCond_Appearing);
    }
    ImGui::SetNextWindowSize({width, height},
                             layout ? ImGuiCond_Appearing : ImGuiCond_FirstUseEver);
}
std::optional<DeveloperPanelLayout> CaptureDeveloperPanel(bool open) {
    // Persist once a move/resize finishes, rather than write the overlay throughout a drag.
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
        return std::nullopt;
    const auto position = ImGui::GetWindowPos();
    // Preserve the expanded size when a panel is collapsed.
    const auto size = ImGui::GetCurrentWindow()->SizeFull;
    return DeveloperPanelLayout{position.x, position.y, size.x, size.y, open};
}
void DrawDeveloperWidget(DeveloperWidgetRegistry& widgets,
                         DeveloperFrameAdapter& frame,
                         const WidgetDef& def,
                         const DrawFn& contents) {
    if (def.id == "world.creature_labels") {
        contents(frame); // Foreground labels have no window or input ownership.
        return;
    }
    const bool passive = def.presentation == Presentation::PassiveOverlay;
    bool visible = true;
    auto side = widgets.Layout(def.id).value_or(DeveloperPanelLayout{}).dock;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings;
    if (passive) {
        flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoMove;
        ImGui::SetNextWindowPos(ImVec2(10.0f, def.id == "perf.hud" ? 10.0f : 60.0f),
                                ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.55f);
    } else {
        PrepareDeveloperPanel(widgets.Layout(def.id),
                              def.id == "world.generation" ? 550.0f : 480.0f,
                              def.id == "world.generation" ? 750.0f : 520.0f);
    }
    if (!passive && !side.empty()) {
        const auto size = ImGui::GetIO().DisplaySize;
        const bool bottom = side == "bottom";
        float count = 0, index = 0;
        bool has_bottom = false;
        for (const auto& other : widgets.List()) {
            if (!widgets.Visible(other.id))
                continue;
            const auto layout = widgets.Layout(other.id);
            if (!layout)
                continue;
            if (layout->dock == "bottom")
                has_bottom = true;
            if (layout->dock == side) {
                if (other.id == def.id)
                    index = count;
                ++count;
            }
        }
        count = std::max(count, 1.0f);
        const float w = bottom ? size.x / count : size.x * 0.38f;
        const float h = bottom ? size.y * 0.33f : size.y * (has_bottom ? 0.67f : 1.0f) / count;
        ImGui::SetNextWindowPos({bottom           ? w * index
                                 : side == "left" ? 0.0f
                                                  : size.x - w,
                                 bottom ? size.y - h : h * index});
        ImGui::SetNextWindowSize({w, h});
        flags |= ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse;
    }
    const auto name = def.title + "###" + def.id;
    if (ImGui::Begin(name.c_str(), passive ? nullptr : &visible, flags)) {
        if (!passive && ImGui::IsWindowFocused())
            widgets.FocusInteraction(def.id);
        if (!passive) {
            if (ImGui::SmallButton(side.empty() ? "Dock" : side.c_str()))
                ImGui::OpenPopup("Position");
            if (ImGui::BeginPopup("Position")) {
                for (const char* location : {"left", "right", "bottom", "floating"}) {
                    if (ImGui::Selectable(location))
                        side = std::string(location) == "floating" ? "" : location;
                }
                ImGui::EndPopup();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%s", def.category.c_str());
            ImGui::Separator();
            if (!def.parameters.empty()) {
                auto& filter = widgets.ParameterFilter(def.id);
                ImGui::InputTextWithHint(
                    "##filter", "Filter parameter IDs", filter.data(), filter.size());
                ImGui::SameLine();
                if (ImGui::SmallButton("Clear"))
                    filter.front() = 0;
                DrawParameters(def.parameters, def.access, widgets.History(def.id), filter.data());
            }
        }
        if (contents)
            contents(frame);
    }
    auto layout = passive ? std::nullopt : CaptureDeveloperPanel(visible);
    ImGui::End();
    if (!visible)
        widgets.SetVisible(def.id, false);
    if (layout) {
        layout->dock = side;
        widgets.SetLayout(def.id, *layout);
    }
}
} // namespace Luminumbra::Client::Debug
