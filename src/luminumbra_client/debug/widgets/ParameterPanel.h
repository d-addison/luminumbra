#pragma once
#include "ui/core/Parameter.h"
#include <array>
#include <cstdio>
#include <imgui.h>

namespace Luminumbra::Client::Debug {
inline bool DrawParameters(const std::vector<UI::Parameter>& parameters,
                           const UI::ParameterAccess& access,
                           UI::Edits& history,
                           const std::string& filter = {}) {
    if (parameters.empty())
        return false;
    if (!access.read || !access.write) {
        ImGui::TextDisabled("Parameter service unavailable");
        return false;
    }
    bool edited = false;
    ImGui::BeginDisabled(history.Empty());
    if (ImGui::Button("Undo edit"))
        edited = history.Undo(access.write);
    ImGui::EndDisabled();
    for (const auto& p : parameters) {
        if (!filter.empty() && p.id.find(filter) == std::string::npos)
            continue;
        ImGui::PushID(p.id.c_str());
        const auto reason = access.unavailable ? access.unavailable(p.id) : std::string{};
        ImGui::BeginDisabled(!reason.empty());
        auto current = access.read(p.id);
        auto next = current;
        ImGui::TextWrapped(
            "%s %s%s", p.label.c_str(), p.units.c_str(), p.restart ? " (restart required)" : "");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", p.tooltip.c_str());
        const float resetWidth = ImGui::CalcTextSize("Default").x +
                                 2 * ImGui::GetStyle().FramePadding.x +
                                 ImGui::GetStyle().ItemSpacing.x;
        const bool stack =
            ImGui::GetContentRegionAvail().x < resetWidth + ImGui::GetFontSize() * 10;
        ImGui::SetNextItemWidth(stack ? -1.0f : -resetWidth);
        bool changed = false;
        if (auto* enabled = std::get_if<bool>(&next))
            changed = ImGui::Checkbox("##value", enabled);
        else if (auto* integer = std::get_if<int>(&next))
            changed = ImGui::InputInt("##value", integer);
        else if (auto* number = std::get_if<double>(&next))
            changed = ImGui::InputDouble("##value", number, p.step, 10 * p.step, "%.8g");
        else if (!p.choices.empty()) {
            const auto& text = std::get<std::string>(current);
            if (ImGui::BeginCombo("##value", text.empty() ? "Default" : text.c_str())) {
                for (const auto& option : p.choices)
                    if (ImGui::Selectable(option.empty() ? "Default" : option.c_str(),
                                          option == text)) {
                        next = option;
                        changed = true;
                    }
                ImGui::EndCombo();
            }
        } else {
            std::array<char, 1024> buffer{};
            std::snprintf(
                buffer.data(), buffer.size(), "%s", std::get<std::string>(current).c_str());
            if (ImGui::InputText("##value", buffer.data(), buffer.size())) {
                changed = true;
                next = std::string(buffer.data());
            }
        }
        bool continuing = ImGui::IsItemActive() && !ImGui::IsItemActivated();
        if (!stack || std::holds_alternative<bool>(next))
            ImGui::SameLine();
        if (ImGui::Button("Default")) {
            next = p.initial;
            changed = true;
            continuing = false;
        }
        if (changed && history.Set(p, current, std::move(next), continuing)) {
            access.write(p.id, current);
            edited = true;
        }
        ImGui::EndDisabled();
        if (!reason.empty())
            ImGui::TextDisabled("%s", reason.c_str());
        ImGui::PopID();
    }
    return edited;
}
} // namespace Luminumbra::Client::Debug
