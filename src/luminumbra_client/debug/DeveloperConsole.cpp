#include "debug/DeveloperConsole.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace Luminumbra::Client::Debug {
namespace {
bool Blank(const std::string& text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c); });
}
const std::string& Text(const CommandArguments& args, std::size_t i) {
    return std::get<std::string>(args[i]);
}
} // namespace
void DeveloperHistory::Submit(const std::string& line, bool persist) {
    if (line.size() > DeveloperCommandRegistry::kInputLimit || Blank(line) ||
        line.find_first_of("\r\n\0", 0, 3) != std::string::npos)
        return;
    if (!m_entries.empty() && m_entries.back() == line) {
        m_persist.back() = m_persist.back() || persist;
    } else {
        if (m_entries.size() == kLimit) {
            m_entries.erase(m_entries.begin());
            m_persist.erase(m_persist.begin());
        }
        m_entries.push_back(line);
        m_persist.push_back(persist);
    }
    m_position = m_entries.size();
    m_draft.clear();
}
bool DeveloperHistory::Restore(std::string_view bytes) {
    if (bytes.size() > kFileLimit)
        return false;
    DeveloperHistory restored;
    std::size_t lines = 0;
    while (!bytes.empty()) {
        const auto end = bytes.find('\n');
        if (++lines > kLimit || end == std::string_view::npos ||
            end > DeveloperCommandRegistry::kInputLimit)
            return false;
        const std::string line(bytes.substr(0, end));
        if (Blank(line) || line.find_first_of("\r\0", 0, 2) != std::string::npos)
            return false;
        restored.Submit(line);
        bytes.remove_prefix(end + 1);
    }
    *this = std::move(restored);
    return true;
}
std::string DeveloperHistory::Serialize() const {
    std::string bytes;
    for (std::size_t i = 0; i < m_entries.size(); ++i) {
        if (m_persist[i]) {
            bytes += m_entries[i];
            bytes += '\n';
        }
    }
    return bytes;
}
std::size_t DeveloperHistory::RetainedBytes() const {
    std::size_t bytes = m_draft.size();
    for (const auto& entry : m_entries)
        bytes += entry.size();
    return bytes;
}
std::string DeveloperHistory::Up(const std::string& draft) {
    if (m_position == m_entries.size())
        m_draft = draft.substr(0, DeveloperCommandRegistry::kInputLimit);
    if (m_position)
        --m_position;
    return m_position < m_entries.size() ? m_entries[m_position] : m_draft;
}
std::string DeveloperHistory::Down() {
    if (m_position < m_entries.size())
        ++m_position;
    return m_position < m_entries.size() ? m_entries[m_position] : m_draft;
}
const std::vector<std::string>& DeveloperHistory::Entries() const {
    return m_entries;
}
DeveloperConsole::DeveloperConsole()
    : m_widgets(m_bindings)
    , m_commands(m_widgets, m_bindings)
    , m_log(std::make_shared<DeveloperLogSink>()) {}
void DeveloperConsole::Initialize(DeveloperHost host, std::vector<WidgetDef> widgets) {
    if (m_initialized)
        return;
    m_initialized = true;
    m_host = std::move(host);
    if (m_host.load_history) {
        std::string bytes;
        if (!m_host.load_history(bytes) || !m_history.Restore(bytes)) {
            m_log->Push(LogSeverity::Warning, "Could not restore console history");
        }
    }
    for (auto& def : widgets) {
        if (def.presentation == Presentation::ActionOnly)
            def.available =
                m_host.renderer_available
                    ? m_host.renderer_available
                    : AvailabilityFn([] { return Availability{false, "Renderer unavailable"}; });
        if (def.id == "console.help") {
            def.available = [] {
                return Availability{};
            };
            def.draw = [help = def](DeveloperFrameAdapter& frame) {
                if (frame.draw)
                    frame.draw(help, {});
            };
        }
        m_widgets.Register(std::move(def));
    }
    m_bindings.conflict_reported = [this](const std::string& message) {
        m_log->Push(LogSeverity::Warning, message);
    };
    RegisterCommands();
    m_widgets.Seal();
    m_commands.Seal();
    m_widgets.changed = [this] {
        PreferencesChanged();
    };
    m_bindings.changed = [this] {
        PreferencesChanged();
    };
}
bool DeveloperConsole::PublishCaptureContext(std::string_view module, std::string_view state) {
    if (!luminumbra::core::ValidInspectionModule(module) || state.size() > 64 * 1024)
        return false;
    const std::string owner(module);
    if (m_captureContext.size() >= 8 && !m_captureContext.contains(owner))
        return false;
    m_captureContext[owner] = state;
    return true;
}
bool DeveloperConsole::UnloadModule(std::string_view module) {
    if (!luminumbra::core::ValidInspectionModule(module))
        return false;
    const std::string owner(module);
    if (!m_widgets.UnregisterModule(owner))
        return false;
    m_inspectors.UnregisterModule(owner);
    m_captureContext.erase(owner);
    if (!m_bindings.Contains(m_capture))
        m_capture.clear();
    m_inventoryAvailability.clear();
    RefreshAvailability();
    return true;
}
DeveloperBindings& DeveloperConsole::Bindings() {
    return m_bindings;
}
DeveloperWidgetRegistry& DeveloperConsole::Widgets() {
    return m_widgets;
}
DeveloperCommandRegistry& DeveloperConsole::Commands() {
    return m_commands;
}
std::shared_ptr<DeveloperLogSink> DeveloperConsole::Log() const {
    return m_log;
}
void DeveloperConsole::SetOpen(bool open) {
    if (open && !m_open) {
        m_shellSequence = m_widgets.NextInteractionSequence();
        m_focusInput = true;
    }
    const bool changed = m_open != open;
    m_open = open;
    if (m_layout) {
        m_layout->open = open;
        if (changed)
            PreferencesChanged();
    }
    if (open)
        RefreshAvailability();
}
bool DeveloperConsole::IsOpen() const {
    return m_open;
}
std::optional<DeveloperPanelLayout> DeveloperConsole::Layout() const {
    return m_layout;
}
void DeveloperConsole::SetLayout(DeveloperPanelLayout layout) {
    if (!ValidDeveloperPanelLayout(layout))
        return;
    layout.open = m_open;
    if (m_layout != layout) {
        m_layout = layout;
        m_dirty = true;
        if (!m_batch_preferences)
            SavePreferences();
    }
}
void DeveloperConsole::RestoreLayout(const DeveloperPanelLayout& layout) {
    if (!ValidDeveloperPanelLayout(layout))
        return;
    m_layout = layout;
    m_open = layout.open;
    m_focusInput = m_open;
    if (m_open)
        m_shellSequence = m_widgets.NextInteractionSequence();
    RefreshAvailability();
}
bool DeveloperConsole::HasInteraction() const {
    return m_open || IsCapturing() || m_widgets.HasInteractivePanel();
}
bool DeveloperConsole::CloseTopInteraction() {
    if (IsCapturing()) {
        m_capture.clear();
        return true;
    }
    if (m_open && m_shellSequence > m_widgets.TopInteractionSequence()) {
        SetOpen(false);
        return true;
    }
    if (m_widgets.CloseTopInteraction())
        return true;
    if (m_open) {
        SetOpen(false);
        return true;
    }
    return false;
}
void DeveloperConsole::BeginRebind(const std::string& action) {
    if (m_bindings.Contains(action))
        m_capture = action;
}
bool DeveloperConsole::IsCapturing() const {
    return !m_capture.empty();
}
void DeveloperConsole::CaptureKey(int key, int mods) {
    if (!IsCapturing())
        return;
    if (key == 256) {
        m_capture.clear();
        return;
    }
    if (IsModifierKey(key))
        return;
    const auto action = std::move(m_capture);
    m_capture.clear();
    RecordResult(m_commands.Dispatch("bind", {action, FormatKeyChord(KeyChord{key, mods & 15})}));
}
void DeveloperConsole::RecordResult(const CommandResult& result) {
    if (!result.message.empty())
        m_log->Push(result.success ? LogSeverity::Info : LogSeverity::Error, result.message);
}
CommandResult DeveloperConsole::Submit(const std::string& line) {
    if (line.size() <= DeveloperCommandRegistry::kInputLimit &&
        line.find_first_not_of(" \t") == std::string::npos)
        return {};
    if (line.size() <= DeveloperCommandRegistry::kInputLimit)
        m_log->Push(LogSeverity::Info, "> " + line);
    auto result = m_commands.Submit(line);
    if (result.status == Commands::Status::UnknownCommand && m_host.submit_session) {
        auto session = m_host.submit_session(line);
        // Admission succeeded. ReportSessionResults logs the outcome after the tick.
        const bool accepted =
            session.status == Commands::Status::Ok || session.status == Commands::Status::Queued;
        if (session.status == Commands::Status::Queued)
            session.message = "Queued for tick " + std::to_string(session.tick);
        result = {accepted, std::move(session.message), session.status};
    }
    m_history.Submit(line, result.success);
    m_historyDirty = m_historyDirty || result.success;
    RecordResult(result);
    return result;
}
CommandResult DeveloperConsole::InvokeAction(const std::string& action) {
    const auto result = m_commands.InvokeAction(action);
    RecordResult(result);
    return result;
}
void DeveloperConsole::ReportSessionResults(std::span<const Commands::HistoryEntry> results) {
    for (const auto& entry : results) {
        auto message = entry.name;
        if (entry.result.tick != 0)
            message += " at tick " + std::to_string(entry.result.tick);
        message += ": " + (entry.result.message.empty() ? "done" : entry.result.message);
        RecordResult(
            {entry.result.status == Commands::Status::Ok, std::move(message), entry.result.status});
    }
}
std::vector<std::string> DeveloperConsole::Complete(std::string_view prefix) const {
    auto matches = m_commands.Complete(prefix);
    const auto* session = m_host.session_commands ? m_host.session_commands() : nullptr;
    if (!session)
        return matches;
    const auto split = prefix.find_first_of(" \t");
    if (split == std::string_view::npos) {
        for (auto& name : session->Complete(prefix))
            matches.push_back(std::move(name));
    } else {
        // Complete an unquoted argument of a session command.
        const auto last = prefix.find_last_of(" \t");
        std::vector<std::string> prior;
        if (prefix.size() <= DeveloperCommandRegistry::kInputLimit &&
            Commands::Registry::Tokenize(prefix.substr(split, last - split), prior).status ==
                Commands::Status::Ok) {
            for (const auto& choice : session->CompleteArgument(
                     prefix.substr(0, split), prior.size(), prefix.substr(last + 1))) {
                if (choice.find_first_of(" \t\"\\") == std::string::npos)
                    matches.push_back(std::string(prefix.substr(0, last + 1)) + choice);
            }
        }
    }
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    if (matches.size() > Commands::Registry::MaxCommands)
        matches.resize(Commands::Registry::MaxCommands);
    return matches;
}
std::string DeveloperConsole::SessionHelp(const std::string& name) const {
    const auto* session = m_host.session_commands ? m_host.session_commands() : nullptr;
    if (!session)
        return {};
    std::string help;
    for (const auto& command : session->Complete("")) {
        if (name.empty() || name == command)
            help += session->Help(command, true) + '\n';
    }
    return help;
}
void DeveloperConsole::PreferencesChanged() {
    RefreshAvailability();
    m_dirty = true;
    if (!m_batch_preferences)
        SavePreferences();
}
bool DeveloperConsole::SavePreferences() {
    if (!m_host.save || !m_host.save()) {
        m_dirty = true;
        RecordResult({false, "Developer preferences save failed; use settings save to retry"});
        return false;
    }
    m_dirty = false;
    return true;
}
void DeveloperConsole::RefreshAvailability() {
    m_refreshInventory = true;
    m_refreshHelp = true;
}
std::string DeveloperConsole::HelpText() const {
    if (m_refreshHelp) {
        m_cachedHelp = m_commands.Help() + WidgetHelp() + BindingHelp();
        m_refreshHelp = false;
    }
    // Session modules can change without a console event, so their help is never cached.
    return m_cachedHelp + SessionHelp();
}
bool DeveloperConsole::Dirty() const {
    return m_dirty;
}
const DeveloperHistory& DeveloperConsole::History() const {
    return m_history;
}
void DeveloperConsole::Shutdown() {
    if (m_historyDirty && m_host.save_history && !m_host.save_history(m_history.Serialize()))
        m_log->Push(LogSeverity::Warning, "Could not save console history");
    m_widgets.Shutdown();
    m_inspectors.Shutdown();
    m_captureContext.clear();
    m_bindings.changed = {};
    m_bindings.external_conflict = {};
    m_bindings.conflict_reported = {};
    m_host = {};
    m_log->Close();
}
std::string DeveloperConsole::WidgetHelp() const {
    std::ostringstream out;
    for (const auto& def : m_widgets.List()) {
        out << def.id << " — " << def.title << " ("
            << (def.presentation == Presentation::ActionOnly ? "action only"
                : m_widgets.Visible(def.id)                  ? "shown"
                                                             : "hidden")
            << ") — " << def.description;
        for (const auto& binding : def.BindingDefinitions())
            out << " / " << binding.id << " = " << FormatKeyChord(m_bindings.Get(binding.id));
        if (def.available) {
            const auto a = def.available();
            if (!a.available)
                out << " — unavailable: " << a.reason;
        }
        out << '\n';
    }
    return out.str();
}
std::string DeveloperConsole::BindingHelp() const {
    std::ostringstream out;
    const struct {
        unsigned mask;
        const char* name;
    } scopes[] = {{Global, "global"}, {Gameplay, "gameplay"}, {FreeCamera, "free camera"}};
    for (const auto& def : m_bindings.List()) {
        out << def.id << " = " << FormatKeyChord(m_bindings.Get(def.id)) << " (scopes: ";
        const char* separator = "";
        for (const auto& scope : scopes) {
            if (def.scopes & scope.mask) {
                out << separator << scope.name;
                separator = ", ";
            }
        }
        if (!*separator)
            out << "none";
        out << ")\n";
    }
    if (m_host.gameplay_help)
        out << m_host.gameplay_help();
    return out.str();
}
void DeveloperConsole::RegisterCommands() {
    auto command = [&](std::string name,
                       std::string description,
                       std::vector<CommandArgument> args,
                       auto execute,
                       AvailabilityFn available = {},
                       Commands::Permission permission = Commands::Permission::Modify) {
        m_commands.Register({std::move(name),
                             std::move(description),
                             std::move(args),
                             std::move(available),
                             execute,
                             permission});
    };
    CommandArgument topic{"command", ArgumentType::String, true};
    topic.suggestions = [this] {
        return m_commands.LocalCommands().Complete("");
    };
    command(
        "help",
        "Generated command syntax, availability and bindings",
        {topic},
        [this](const CommandArguments& args) {
            const auto topic_name = args.empty() ? std::string{} : Text(args, 0);
            const auto help = m_commands.Help(topic_name) + SessionHelp(topic_name);
            return CommandResult{!help.empty(),
                                 help.empty() ? "Unknown command"
                                              : help + (args.empty() ? BindingHelp() : "")};
        },
        {},
        Commands::Permission::ReadOnly);
    command(
        "widgets",
        "List widget inventory",
        {},
        [this](const CommandArguments&) { return CommandResult{true, WidgetHelp()}; },
        {},
        Commands::Permission::ReadOnly);
    for (const std::string operation : {"show", "hide", "toggle"}) {
        command("widget " + operation,
                "Change widget visibility",
                {{"id", ArgumentType::WidgetId}},
                [this, operation](const CommandArguments& args) {
                    const auto& id = Text(args, 0);
                    const auto* def = m_widgets.Find(id);
                    if (!def || def->presentation == Presentation::ActionOnly)
                        return CommandResult{
                            false, "This action has no panel", Commands::Status::Unavailable};
                    const bool changed = operation == "toggle"
                                             ? m_widgets.Toggle(id)
                                             : m_widgets.SetVisible(id, operation == "show");
                    const auto available = def->available ? def->available() : Availability{};
                    return CommandResult{
                        changed,
                        available.available
                            ? ""
                            : "Visibility preference updated; presentation unavailable: " +
                                  available.reason};
                });
    }
    command("bind",
            "Rebind a widget or action",
            {{"action", ArgumentType::ActionId}, {"chord", ArgumentType::KeyChord}},
            [this](const CommandArguments& args) {
                std::string error;
                const bool ok =
                    m_bindings.Rebind(Text(args, 0), std::get<KeyChord>(args[1]), error);
                return CommandResult{ok, error};
            });
    command("unbind",
            "Remove an action binding",
            {{"action", ArgumentType::ActionId}},
            [this](const CommandArguments& args) {
                std::string error;
                const bool ok = m_bindings.Rebind(Text(args, 0), std::nullopt, error);
                return CommandResult{ok, error};
            });
    command(
        "bindings",
        "Show resolved developer and gameplay bindings",
        {},
        [this](const CommandArguments&) { return CommandResult{true, BindingHelp()}; },
        {},
        Commands::Permission::ReadOnly);
    command("console toggle",
            "Open or close the developer console",
            {},
            [this](const CommandArguments&) {
                SetOpen(!m_open);
                return CommandResult{};
            });
    auto host_command = [&](const std::string& name,
                            std::string description,
                            std::vector<CommandArgument> args,
                            bool renderer) {
        command(
            name,
            std::move(description),
            std::move(args),
            [this, name](const CommandArguments& values) {
                if (name == "shader reload" && !values.empty() && Text(values, 0) != "all") {
                    const auto names =
                        m_host.shader_names ? m_host.shader_names() : std::vector<std::string>{};
                    if (std::find(names.begin(), names.end(), Text(values, 0)) == names.end())
                        return CommandResult{false,
                                             "Unknown shader: " + Text(values, 0),
                                             Commands::Status::InvalidInput};
                }
                return m_host.execute(name, values);
            },
            [this, renderer, name] {
                if (name == "player noclip" && !m_host.allow_noclip)
                    return Availability{false, "Free flight requires the QA client"};
                if (renderer) {
                    const auto availability = m_host.renderer_available
                                                  ? m_host.renderer_available()
                                                  : Availability{false, "Renderer unavailable"};
                    if (!availability.available)
                        return availability;
                }
                return m_host.execute ? Availability{}
                                      : Availability{false, "Client service unavailable"};
            });
    };
    CommandArgument shader{"shader", ArgumentType::String, true};
    shader.suggestions = [this] {
        std::vector<std::string> names{"all"};
        if (m_host.shader_names && m_host.renderer_available &&
            m_host.renderer_available().available) {
            const auto registered = m_host.shader_names();
            names.insert(names.end(), registered.begin(), registered.end());
        }
        return names;
    };
    host_command("shader reload", "Queue rollback-safe shader reload", {shader}, true);
    host_command("shader watch",
                 "Enable independent shader watcher",
                 {{"enabled", ArgumentType::Bool}},
                 true);
    host_command("render debug",
                 "Select G-buffer view",
                 {{"mode",
                   ArgumentType::Enum,
                   false,
                   {"off", "albedo", "normal", "depth", "material", "position"}}},
                 true);
    host_command("render debug-cycle", "Cycle G-buffer views", {}, true);
    host_command(
        "render wireframe", "Set wireframe effect", {{"enabled", ArgumentType::Bool}}, true);
    host_command("render lod-crossfade-all",
                 "Fade every mesh LOD change with temporal AA",
                 {{"enabled", ArgumentType::Bool}},
                 true);
    host_command("render wireframe-toggle", "Toggle wireframe effect", {}, true);
    host_command("player noclip", "Toggle free flight (noclip)", {}, false);
    host_command("player hearth",
                 "Place a stand-in hearth ahead; the open share of its sky is 0 to 1",
                 {{"sky_open", ArgumentType::Float, true, {}, 0.0f, 1.0f}},
                 false);
    host_command(
        "time scale", "Set runtime time scale (0–16)", {{"value", ArgumentType::Float}}, false);
    for (const std::string op : {"slower", "faster", "reset"})
        host_command("time " + op, "Adjust runtime time scale", {}, false);
    command("settings save",
            "Save user preferences; retry failed save",
            {},
            [this](const CommandArguments&) { return CommandResult{SavePreferences(), {}}; });
    command("settings defaults developer",
            "Reset only developer visibility and bindings",
            {},
            [this](const CommandArguments&) {
                m_batch_preferences = true;
                m_widgets.RestoreDefaults();
                m_batch_preferences = false;
                return CommandResult{SavePreferences(), {}};
            });
    command(
        "capture bundle",
        "Save next frame locally. Private adds logs, pose and module state. "
        "Private-renderdoc also requests a GPU capture",
        {{"mode", ArgumentType::Enum, true, {"public", "private", "private-renderdoc"}}},
        [this](const CommandArguments& args) {
            const auto mode = args.empty() || Text(args, 0) == "public" ? BundleMode::Public
                              : Text(args, 0) == "private"              ? BundleMode::Private
                                                           : BundleMode::PrivateRenderDoc;
            return m_host.queue_bundle(mode);
        },
        [this] {
            if (!m_host.queue_bundle)
                return Availability{false, "Local capture unavailable"};
            return m_host.renderer_available ? m_host.renderer_available() : Availability{};
        });
    m_commands.RegisterLocal(
        {"log clear", "Clear console records", {}, {}, [this](const CommandArguments&) {
             m_log->Clear();
             return CommandResult{};
         }});
    m_commands.RegisterLocal({"log level",
                              "Filter console display only",
                              {{"level",
                                ArgumentType::Enum,
                                false,
                                {"trace", "debug", "info", "warning", "error", "critical"}}},
                              {},
                              [this](const CommandArguments& args) {
                                  const std::vector<std::string> levels{
                                      "trace", "debug", "info", "warning", "error", "critical"};
                                  m_minimum = static_cast<LogSeverity>(
                                      std::find(levels.begin(), levels.end(), Text(args, 0)) -
                                      levels.begin());
                                  return CommandResult{};
                              }});
    m_bindings.Register({"console.toggle", KeyChord{290, 0}});
    m_commands.BindAction("console.toggle", "console toggle");
    m_commands.BindAction("shader.reload", "shader reload");
    m_commands.BindAction("render.debug-cycle", "render debug-cycle");
    m_commands.BindAction("render.wireframe-toggle", "render wireframe-toggle");
    m_commands.BindAction("time.slower", "time slower");
    m_commands.BindAction("time.faster", "time faster");
    m_commands.BindAction("time.reset", "time reset");
    for (const auto& def : m_widgets.List())
        if (def.presentation != Presentation::ActionOnly && def.shortcuts.empty())
            m_commands.BindAction(def.id, "widget toggle", {def.id});
}
} // namespace Luminumbra::Client::Debug
