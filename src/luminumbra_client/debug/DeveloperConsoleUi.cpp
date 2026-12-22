#include "debug/DeveloperConsole.h"
#include "debug/widgets/DeveloperWidgetUi.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <imgui.h>

namespace Luminumbra::Client::Debug {
void DeveloperConsole::Draw(DeveloperFrameAdapter& frame) {
    m_widgets.DrawVisible(frame, Presentation::PassiveOverlay);
    if (m_open) {
        if (m_refreshInventory) {
            for (const auto& def : m_widgets.List())
                m_inventoryAvailability[def.id] = def.available ? def.available() : Availability{};
            m_refreshInventory = false;
        }
        PrepareDeveloperPanel(Layout(), 820, 650);
        const bool was_open = m_open;
        bool open = was_open;
        if (ImGui::Begin("Developer console", &open, ImGuiWindowFlags_NoSavedSettings)) {
            if (ImGui::IsWindowFocused())
                m_shellSequence = m_widgets.NextInteractionSequence();
            if (ImGui::Button("Refresh services"))
                RefreshAvailability();
            if (m_dirty && ImGui::Button("Retry saving preferences"))
                SavePreferences();
            if (IsCapturing())
                ImGui::Text("Binding %s: press a key (Escape cancels)", m_capture.c_str());
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint(
                "##Palette", "Find modules or commands", m_search.data(), m_search.size());
            const std::string search = m_search.data();
            const auto matches = [&](const std::string& text) {
                return search.empty() || std::search(text.begin(),
                                                     text.end(),
                                                     search.begin(),
                                                     search.end(),
                                                     [](unsigned char a, unsigned char b) {
                                                         return std::tolower(a) == std::tolower(b);
                                                     }) != text.end();
            };
            if (ImGui::BeginChild("Inventory",
                                  ImVec2(0, ImGui::GetWindowHeight() * 0.32f),
                                  true,
                                  ImGuiWindowFlags_HorizontalScrollbar)) {
                if (!search.empty()) {
                    for (const auto& command : m_commands.List()) {
                        if (!matches(command.name + " " + command.description))
                            continue;
                        if (ImGui::Selectable(
                                ("> " + command.name + "   " + command.description).c_str())) {
                            std::snprintf(m_input.data(),
                                          m_input.size(),
                                          "%s%s",
                                          command.name.c_str(),
                                          command.arguments.empty() ? "" : " ");
                            m_focusInput = true;
                        }
                    }
                }
                for (const auto& def : m_widgets.List()) {
                    const bool module = matches(def.id + " " + def.title + " " + def.category +
                                                " " + def.description);
                    bool parameter = false;
                    const auto* fields = !search.empty() && def.current_fields
                                             ? def.current_fields()
                                             : &def.parameters;
                    if (!search.empty() && fields)
                        for (const auto& p : *fields) {
                            if (!matches(p.id + " " + p.label + " " + p.tooltip))
                                continue;
                            parameter = true;
                            if (ImGui::Selectable(
                                    (def.title + " / " + p.label + "##" + def.id + p.id).c_str())) {
                                auto& filter = m_widgets.ParameterFilter(def.id);
                                std::snprintf(filter.data(), filter.size(), "%s", p.id.c_str());
                                m_widgets.SetVisible(def.id, true);
                                ImGui::SetWindowFocus((def.title + "###" + def.id).c_str());
                            }
                        }
                    if (!module && !parameter)
                        continue;
                    ImGui::PushID(def.id.c_str());
                    const auto& available = m_inventoryAvailability.at(def.id);
                    const bool action_only = def.presentation == Presentation::ActionOnly;
                    ImGui::TextWrapped("%s %s / %s - %s",
                                       def.icon.c_str(),
                                       def.category.c_str(),
                                       def.title.c_str(),
                                       action_only                 ? "action only"
                                       : m_widgets.Visible(def.id) ? "shown"
                                                                   : "hidden");
                    ImGui::TextWrapped("%s", def.description.c_str());
                    if (!available.available) {
                        ImGui::PushStyleColor(ImGuiCol_Text,
                                              ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                        ImGui::TextWrapped("Unavailable: %s", available.reason.c_str());
                        ImGui::PopStyleColor();
                    }
                    if (!action_only) {
                        if (ImGui::Button("Toggle"))
                            RecordResult(m_commands.Dispatch("widget toggle", {def.id}));
                        ImGui::SameLine();
                        if (ImGui::Button("Show"))
                            RecordResult(m_commands.Dispatch("widget show", {def.id}));
                        ImGui::SameLine();
                        if (ImGui::Button("Hide"))
                            RecordResult(m_commands.Dispatch("widget hide", {def.id}));
                    }
                    for (const auto& binding : def.BindingDefinitions()) {
                        ImGui::PushID(binding.id.c_str());
                        ImGui::TextWrapped("%s: %s",
                                           binding.id.c_str(),
                                           FormatKeyChord(m_bindings.Get(binding.id)).c_str());
                        if (!def.shortcuts.empty()) {
                            ImGui::BeginDisabled(!available.available);
                            if (ImGui::Button("Run"))
                                InvokeAction(binding.id);
                            ImGui::EndDisabled();
                        }
                        if (!def.shortcuts.empty())
                            ImGui::SameLine();
                        if (ImGui::Button("Rebind"))
                            BeginRebind(binding.id);
                        ImGui::SameLine();
                        if (ImGui::Button("Unbind"))
                            RecordResult(m_commands.Dispatch("unbind", {binding.id}));
                        ImGui::PopID();
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
            if (ImGui::CollapsingHeader("Actions and resolved bindings")) {
                for (const auto& def : m_bindings.List()) {
                    bool module_binding = false;
                    for (const auto& widget : m_widgets.List())
                        for (const auto& binding : widget.BindingDefinitions())
                            module_binding = module_binding || binding.id == def.id;
                    if (module_binding)
                        continue;
                    ImGui::PushID(def.id.c_str());
                    ImGui::TextWrapped(
                        "%s: %s", def.id.c_str(), FormatKeyChord(m_bindings.Get(def.id)).c_str());
                    if (ImGui::Button("Rebind"))
                        BeginRebind(def.id);
                    ImGui::SameLine();
                    if (ImGui::Button("Unbind"))
                        RecordResult(m_commands.Dispatch("unbind", {def.id}));
                    ImGui::PopID();
                }
            }
            if (ImGui::Button("Help"))
                Submit("help");
            ImGui::SameLine();
            if (ImGui::Button("Clear log"))
                Submit("log clear");
            if (ImGui::BeginChild("Log", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), true)) {
                const bool follow = ImGui::GetScrollY() >= ImGui::GetScrollMaxY();
                const auto records = m_log->Snapshot(m_minimum);
                if (records.empty())
                    ImGui::TextDisabled("No log entries");
                for (const auto& record : records) {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        record.timestamp.time_since_epoch())
                                        .count();
                    ImGui::Text("%llu / %lld / %d",
                                static_cast<unsigned long long>(record.sequence),
                                static_cast<long long>(ms),
                                static_cast<int>(record.severity));
                    ImGui::TextWrapped("%s", record.message.c_str());
                    if (record.truncated)
                        ImGui::TextDisabled("Message truncated");
                }
                if (follow)
                    ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndChild();
            auto input_callback = [](ImGuiInputTextCallbackData* data) {
                auto* console = static_cast<DeveloperConsole*>(data->UserData);
                if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
                    const std::string_view prefix(data->Buf,
                                                  static_cast<std::size_t>(data->CursorPos));
                    const auto candidates = console->m_commands.Complete(prefix);
                    if (candidates.empty())
                        return 0;
                    std::string replacement = candidates.front();
                    if (candidates.size() > 1) {
                        const auto shared = std::mismatch(replacement.begin(),
                                                          replacement.end(),
                                                          candidates.back().begin(),
                                                          candidates.back().end());
                        replacement.erase(shared.first, replacement.end());
                        std::string suggestions;
                        for (const auto& match : candidates) {
                            if (suggestions.size() >= DeveloperLogSink::kMessageLimit)
                                break;
                            suggestions += match + "\n";
                        }
                        console->m_log->Push(LogSeverity::Info, suggestions);
                    }
                    const auto suffix =
                        static_cast<std::size_t>(data->BufTextLen - data->CursorPos);
                    if (replacement.size() + suffix <= DeveloperCommandRegistry::kInputLimit &&
                        replacement.size() > prefix.size()) {
                        data->DeleteChars(0, data->CursorPos);
                        data->InsertChars(0, replacement.c_str());
                    }
                    return 0;
                }
                const auto line = data->EventKey == ImGuiKey_UpArrow
                                      ? console->m_history.Up(data->Buf)
                                      : console->m_history.Down();
                data->DeleteChars(0, data->BufTextLen);
                data->InsertChars(0, line.c_str());
                return 0;
            };
            if (m_focusInput) {
                ImGui::SetKeyboardFocusHere();
                m_focusInput = false;
            }
            if (ImGui::InputText("Command",
                                 m_input.data(),
                                 m_input.size(),
                                 ImGuiInputTextFlags_EnterReturnsTrue |
                                     ImGuiInputTextFlags_CallbackHistory |
                                     ImGuiInputTextFlags_CallbackCompletion,
                                 input_callback,
                                 this)) {
                Submit(m_input.data());
                m_input[0] = '\0';
                ImGui::SetKeyboardFocusHere(-1);
            }
        }
        const auto layout = CaptureDeveloperPanel(open);
        ImGui::End();
        if (open != was_open)
            SetOpen(open);
        if (layout)
            SetLayout(*layout);
    }
    DeveloperFrameAdapter panels = frame;
    panels.draw = [this, draw = frame.draw](const WidgetDef& def, const DrawFn& contents) {
        if (!draw)
            return;
        if (def.id == "console.help") {
            draw(def, [this](DeveloperFrameAdapter&) {
                const auto help = HelpText();
                ImGui::TextUnformatted(help.c_str());
            });
        } else
            draw(def, contents);
    };
    m_widgets.DrawVisible(panels, Presentation::ConsolePanel);
}
} // namespace Luminumbra::Client::Debug
