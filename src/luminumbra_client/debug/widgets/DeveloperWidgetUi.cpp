#include "debug/widgets/DeveloperWidgetUi.h"

#include "debug/widgets/ParameterPanel.h"
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <imgui.h>
#include <imgui_internal.h>

namespace Luminumbra::Client::Debug {
void ApplyDeveloperTheme(const UI::Theme& theme, const std::string& asset_root) {
    auto& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    if (!asset_root.empty() && !io.FontDefault) {
        const auto path = asset_root + "data/fonts/Lora/static/Lora-Medium.ttf";
        std::error_code error;
        if (std::filesystem::is_regular_file(path, error))
            io.FontDefault = io.Fonts->AddFontFromFileTTF(path.c_str(), 16.0f);
    }
    auto& style = ImGui::GetStyle();
    style.WindowPadding = {16, 12};
    style.FramePadding = {12, 8};
    style.ItemSpacing = {8, 8};
    style.WindowTitleAlign = {0.04f, 0.5f};
    style.WindowRounding = theme.id == "B" ? 12.0f : 3.0f;
    style.FrameRounding = theme.id == "B" ? 7.0f : 2.0f;
    style.ChildRounding = style.FrameRounding;
    style.GrabRounding = style.FrameRounding;
    style.ScrollbarSize = 13;
    style.GrabMinSize = 28;
    style.FrameBorderSize = 1;
    style.DisabledAlpha = 0.9f;
    const auto color = [&](const char* role, float alpha = 1.0f) {
        const auto& hex = theme.colors.at(role);
        unsigned rgb = 0;
        std::from_chars(hex.data() + 1, hex.data() + hex.size(), rgb, 16);
        return ImVec4(static_cast<float>(rgb >> 16) / 255,
                      static_cast<float>((rgb >> 8) & 255u) / 255,
                      static_cast<float>(rgb & 255u) / 255,
                      alpha);
    };
    auto& colors = style.Colors;
    // Includes tabs, plots, navigation, resize and drag indicators.
    for (auto& slot : colors)
        slot = color("accent");
    for (auto slot : {ImGuiCol_ChildBg,
                      ImGuiCol_TitleBgCollapsed,
                      ImGuiCol_ScrollbarBg,
                      ImGuiCol_TableRowBg,
                      ImGuiCol_TabDimmed})
        colors[slot] = color("paper");
    for (auto slot : {ImGuiCol_Border,
                      ImGuiCol_Separator,
                      ImGuiCol_TableBorderStrong,
                      ImGuiCol_TableBorderLight,
                      ImGuiCol_TreeLines,
                      ImGuiCol_ResizeGrip,
                      ImGuiCol_ScrollbarGrab})
        colors[slot] = color("rule");
    for (auto slot : {ImGuiCol_FrameBg,
                      ImGuiCol_Button,
                      ImGuiCol_Tab,
                      ImGuiCol_Header,
                      ImGuiCol_TitleBg,
                      ImGuiCol_MenuBarBg,
                      ImGuiCol_TableHeaderBg,
                      ImGuiCol_TabDimmedSelected})
        colors[slot] = color("field");
    for (auto slot : {ImGuiCol_FrameBgHovered,
                      ImGuiCol_ButtonHovered,
                      ImGuiCol_TabHovered,
                      ImGuiCol_HeaderHovered,
                      ImGuiCol_TitleBgActive,
                      ImGuiCol_TabSelected})
        colors[slot] = color("hover");
    for (auto slot : {ImGuiCol_FrameBgActive,
                      ImGuiCol_ButtonActive,
                      ImGuiCol_HeaderActive,
                      ImGuiCol_TextSelectedBg})
        colors[slot] = color("hover");
    colors[ImGuiCol_ButtonActive] = colors[ImGuiCol_FrameBgActive] = colors[ImGuiCol_HeaderActive] =
        color("paper");
    for (auto slot : {ImGuiCol_SliderGrabActive,
                      ImGuiCol_CheckMark,
                      ImGuiCol_NavCursor,
                      ImGuiCol_ResizeGripActive,
                      ImGuiCol_SeparatorActive,
                      ImGuiCol_ScrollbarGrabActive,
                      ImGuiCol_PlotLinesHovered,
                      ImGuiCol_PlotHistogramHovered})
        colors[slot] = color("highlight");
    colors[ImGuiCol_BorderShadow] = color("paper", 0.4f);
    colors[ImGuiCol_WindowBg] = color("panel", 0.97f);
    colors[ImGuiCol_PopupBg] = colors[ImGuiCol_TableRowBgAlt] = color("panel");
    colors[ImGuiCol_ModalWindowDimBg] = colors[ImGuiCol_NavWindowingDimBg] = color("paper", 0.7f);
    colors[ImGuiCol_Text] = color("ink");
    colors[ImGuiCol_TextDisabled] = color("muted");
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
    DrawDeveloperWidget(widgets, frame, def, contents, nullptr);
}
void DrawDeveloperWidget(DeveloperWidgetRegistry& widgets,
                         DeveloperFrameAdapter& frame,
                         const WidgetDef& def,
                         const DrawFn& contents,
                         OverlayPlacement* overlay) {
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
        ImGui::SetNextWindowPos(overlay ? ImVec2(overlay->x, overlay->y)
                                        : ImVec2(10.0f, def.id == "perf.hud" ? 10.0f : 60.0f),
                                ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.95f * (overlay ? overlay->opacity : 1.0f));
        if (overlay)
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * overlay->opacity);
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
            if (ImGui::Button(side.empty() ? "Dock" : side.c_str()))
                ImGui::OpenPopup("Position");
            if (ImGui::BeginPopup("Position")) {
                for (const char* location : {"left", "right", "bottom", "floating"}) {
                    if (ImGui::Selectable(location))
                        side = std::string(location) == "floating" ? "" : location;
                }
                ImGui::EndPopup();
            }
            ImGui::SameLine();
            ImGui::TextColored(
                ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "%s", def.category.c_str());
            ImGui::Separator();
            if (!def.parameters.empty()) {
                auto& filter = widgets.ParameterFilter(def.id);
                ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Clear").x -
                                        2 * ImGui::GetStyle().FramePadding.x -
                                        ImGui::GetStyle().ItemSpacing.x);
                ImGui::InputTextWithHint("##filter", "Filter", filter.data(), filter.size());
                ImGui::SameLine();
                if (ImGui::Button("Clear"))
                    filter.front() = 0;
                DrawParameters(def.parameters, def.access, widgets.History(def.id), filter.data());
            }
        }
        if (passive && overlay)
            ImGui::SetWindowFontScale(overlay->scale);
        if (contents)
            contents(frame);
        if (passive && overlay) {
            const auto size = ImGui::GetWindowSize();
            overlay->width = size.x;
            overlay->height = size.y;
        }
    }
    auto layout = passive ? std::nullopt : CaptureDeveloperPanel(visible);
    ImGui::End();
    if (passive && overlay)
        ImGui::PopStyleVar();
    if (!visible)
        widgets.SetVisible(def.id, false);
    if (layout) {
        layout->dock = side;
        widgets.SetLayout(def.id, *layout);
    }
}
} // namespace Luminumbra::Client::Debug
