#include "debug/DeveloperCommandRegistry.h"

#include <algorithm>
#include <sstream>
#include <utility>

namespace Luminumbra::Client::Debug {
namespace {
std::string LocalName(std::string name) {
    std::replace(name.begin(), name.end(), ' ', '.');
    if (name.find('.') == std::string::npos)
        return "console." + name;
    return name;
}
CommandResult ToClient(const Commands::Result& result) {
    return {result.status == Commands::Status::Ok, result.message, result.status};
}
std::string QuoteChoice(const std::string& value) {
    if (value.find_first_of(" \t\"\\") == std::string::npos)
        return value;
    std::string quoted = "\"";
    for (const char c : value) {
        if (c == '\\' || c == '"')
            quoted += '\\';
        quoted += c;
    }
    return quoted + '"';
}
} // namespace

Commands::Availability DeveloperCommandRegistry::CommandAdapter::Available(void* state) {
    const auto& def = static_cast<const CommandAdapter*>(state)->command;
    const auto availability = def.available ? def.available() : Availability{};
    return {availability.available, availability.reason};
}
Commands::Result
DeveloperCommandRegistry::CommandAdapter::Execute(void* state,
                                                  const Commands::Invocation& invocation) {
    const auto& adapter = *static_cast<const CommandAdapter*>(state);
    CommandArguments arguments;
    arguments.reserve(invocation.arguments.size());
    for (const auto& value : invocation.arguments) {
        const auto type = adapter.command.arguments[arguments.size()].type;
        if (type == ArgumentType::WidgetId || type == ArgumentType::ActionId ||
            type == ArgumentType::KeyChord) {
            const auto& text = std::get<std::string>(value);
            if (type == ArgumentType::WidgetId && !adapter.widgets.Find(text))
                return {Commands::Status::InvalidInput, "Unknown widget: " + text};
            if (type == ArgumentType::ActionId && !adapter.bindings.Contains(text))
                return {Commands::Status::InvalidInput, "Unknown action: " + text};
            if (type == ArgumentType::KeyChord) {
                const auto chord = ParseKeyChord(text);
                if (!chord)
                    return {Commands::Status::InvalidInput, "Invalid key chord"};
                arguments.emplace_back(*chord);
                continue;
            }
        }
        std::visit([&](const auto& typed) { arguments.emplace_back(typed); }, value);
    }
    const auto result = adapter.command.execute(arguments);
    const auto status = !result.success && result.status == Commands::Status::Ok
                            ? Commands::Status::Failed
                            : result.status;
    return {status, result.message};
}

DeveloperCommandRegistry::DeveloperCommandRegistry(DeveloperWidgetRegistry& widgets,
                                                   DeveloperBindings& bindings)
    : m_widgets(widgets)
    , m_bindings(bindings) {
    // Adapters borrow definitions. The registration cap prevents reallocation.
    m_commands.reserve(Commands::Registry::MaxCommands);
}
bool DeveloperCommandRegistry::Register(CommandDef def) {
    if (m_sealed || !def.execute || def.name.empty() ||
        def.name.size() > Commands::Registry::MaxName || def.description.size() > kInputLimit ||
        def.arguments.size() > Commands::Registry::MaxArguments ||
        m_commands.size() == Commands::Registry::MaxCommands)
        return false;

    Commands::Definition definition;
    definition.name = LocalName(def.name);
    definition.description = def.description;
    definition.permission = def.permission;
    definition.extended_output = def.permission == Commands::Permission::ReadOnly;
    for (const auto& argument : def.arguments) {
        if (argument.name.size() > Commands::Registry::MaxName ||
            argument.values.size() > Commands::Registry::MaxChoices ||
            std::any_of(argument.values.begin(), argument.values.end(), [](const auto& value) {
                return value.size() > kInputLimit;
            }))
            return false;
        Commands::ArgumentType type;
        switch (argument.type) {
            case ArgumentType::Bool:
                type = Commands::ArgumentType::Bool;
                break;
            case ArgumentType::Float:
                type = Commands::ArgumentType::Float;
                break;
            case ArgumentType::Enum:
                type = Commands::ArgumentType::Enum;
                break;
            case ArgumentType::String:
            case ArgumentType::WidgetId:
            case ArgumentType::ActionId:
            case ArgumentType::KeyChord:
                type = Commands::ArgumentType::String;
                break;
            default:
                return false;
        }
        definition.arguments.push_back({argument.name,
                                        type,
                                        argument.optional,
                                        argument.values,
                                        argument.minimum,
                                        argument.maximum});
    }
    m_commands.push_back(std::move(def));
    m_adapters.push_back({m_commands.back(), m_widgets, m_bindings});
    definition.state = &m_adapters.back();
    definition.available = CommandAdapter::Available;
    definition.execute = CommandAdapter::Execute;
    if (!m_localRegistry.Register(definition)) {
        m_adapters.pop_back();
        m_commands.pop_back();
        return false;
    }
    return true;
}
bool DeveloperCommandRegistry::RegisterLocal(CommandDef def) {
    for (const auto& arg : def.arguments)
        if (arg.type == ArgumentType::WidgetId || arg.type == ArgumentType::ActionId ||
            arg.type == ArgumentType::KeyChord)
            return false;
    return Register(std::move(def));
}
const Commands::Registry& DeveloperCommandRegistry::LocalCommands() const {
    return m_localRegistry;
}
void DeveloperCommandRegistry::Seal() {
    m_sealed = true;
    m_localRegistry.Seal();
}
const std::vector<CommandDef>& DeveloperCommandRegistry::List() const {
    return m_commands;
}
CommandResult DeveloperCommandRegistry::Dispatch(const std::string& name,
                                                 const std::vector<std::string>& arguments,
                                                 Commands::Context context) const {
    if (name.size() > Commands::Registry::MaxName)
        return {false, "Command name exceeds limit", Commands::Status::InvalidInput};
    const auto result = m_localRegistry.Dispatch(LocalName(name), arguments, context);
    if (result.status == Commands::Status::InvalidInput &&
        result.message.starts_with("Invalid arity:"))
        return {false, "Invalid arity: " + Help(name, false), result.status};
    return ToClient(result);
}
CommandResult DeveloperCommandRegistry::Submit(const std::string& line) const {
    std::vector<std::string> tokens;
    const auto parsed = Commands::Registry::Tokenize(line, tokens);
    if (parsed.status != Commands::Status::Ok || tokens.empty())
        return ToClient(parsed);
    // Longest registered prefix preserves spaced subcommands and quoted names.
    std::string selected = tokens.front();
    std::size_t prefix = 1;
    std::string name;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i)
            name += ' ';
        name += tokens[i];
        if (name.size() > Commands::Registry::MaxName)
            break;
        for (const auto& def : m_commands)
            if (def.name == name) {
                selected = name;
                prefix = i + 1;
                break;
            }
    }
    return Dispatch(selected,
                    {tokens.begin() + static_cast<std::ptrdiff_t>(prefix), tokens.end()},
                    {Commands::EntryPoint::Console, Commands::Authority::Local});
}
std::string DeveloperCommandRegistry::Help(const std::string& name, bool query_availability) const {
    if (name.size() > Commands::Registry::MaxName)
        return {};
    std::ostringstream out;
    for (const auto& def : m_commands) {
        const auto canonical = LocalName(def.name);
        if (!name.empty() && def.name != name && canonical != name)
            continue;
        auto help = m_localRegistry.Help(canonical, query_availability);
        help.replace(0, canonical.size(), def.name);
        out << help;
        for (const auto& [id, action] : m_actions)
            if (m_bindings.Contains(id) && (action.first == def.name || action.first == canonical))
                out << " [" << id << ": " << FormatKeyChord(m_bindings.Get(id)) << ']';
        out << '\n';
    }
    return out.str();
}
std::vector<std::string> DeveloperCommandRegistry::Complete(std::string_view prefix) const {
    if (prefix.size() > kInputLimit ||
        prefix.find_first_of("\r\n\0", 0, 3) != std::string_view::npos)
        return {};
    std::vector<std::string> matches;
    const auto split = prefix.find_last_of(" \t");
    const auto base = prefix.substr(0, split == std::string_view::npos ? 0 : split + 1);
    auto partial = prefix.substr(base.size());
    if (partial.starts_with('"'))
        partial.remove_prefix(1);
    for (const auto& def : m_commands) {
        const auto canonical = LocalName(def.name);
        if (def.name.starts_with(prefix))
            matches.push_back(def.name);
        else if (prefix.find('.') != std::string_view::npos && canonical.starts_with(prefix))
            matches.push_back(canonical);
        const auto& name = base.starts_with(canonical) ? canonical : def.name;
        if (!base.starts_with(name) || base.size() <= name.size() ||
            (base[name.size()] != ' ' && base[name.size()] != '\t'))
            continue;
        std::vector<std::string> prior;
        if (Commands::Registry::Tokenize(base.substr(name.size()), prior).status !=
                Commands::Status::Ok ||
            prior.size() >= def.arguments.size())
            continue;
        auto choices = m_localRegistry.CompleteArgument(canonical, prior.size(), partial);
        const auto& argument = def.arguments[prior.size()];
        const auto type = argument.type;
        if (type == ArgumentType::WidgetId) {
            for (const auto& widget : m_widgets.List())
                if (widget.presentation != Presentation::ActionOnly)
                    choices.push_back(widget.id);
        } else if (type == ArgumentType::ActionId) {
            for (const auto& binding : m_bindings.List())
                choices.push_back(binding.id);
        } else if (type == ArgumentType::String && argument.suggestions) {
            choices = argument.suggestions();
        }
        for (const auto& choice : choices) {
            if (choice.empty() || choice.size() > kInputLimit - base.size() ||
                choice.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
                !choice.starts_with(partial))
                continue;
            auto line = std::string(base) + QuoteChoice(choice);
            if (line.size() <= kInputLimit)
                matches.push_back(std::move(line));
        }
    }
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    if (matches.size() > Commands::Registry::MaxCommands)
        matches.resize(Commands::Registry::MaxCommands);
    return matches;
}
bool DeveloperCommandRegistry::BindAction(const std::string& id,
                                          const std::string& command,
                                          std::vector<std::string> arguments) {
    if (m_sealed || id.size() > Commands::Registry::MaxName ||
        command.size() > Commands::Registry::MaxName || !m_bindings.Contains(id) ||
        m_actions.contains(id) || arguments.size() > Commands::Registry::MaxArguments ||
        m_actions.size() == Commands::Registry::MaxCommands ||
        std::none_of(m_commands.begin(), m_commands.end(), [&](const auto& def) {
            return def.name == command || LocalName(def.name) == command;
        }))
        return false;
    std::size_t bytes = command.size();
    for (const auto& argument : arguments) {
        if (bytes == kInputLimit || argument.size() >= kInputLimit - bytes ||
            argument.find_first_of("\r\n\0", 0, 3) != std::string::npos)
            return false;
        bytes += argument.size() + 1;
    }
    m_actions.emplace(id, std::make_pair(command, std::move(arguments)));
    return true;
}
CommandResult DeveloperCommandRegistry::InvokeAction(const std::string& id) const {
    const auto it = m_actions.find(id);
    if (it == m_actions.end() || !m_bindings.Contains(id))
        return {false,
                "Unknown action: " + id.substr(0, Commands::Registry::MaxName),
                Commands::Status::UnknownCommand};
    return Dispatch(it->second.first,
                    it->second.second,
                    {Commands::EntryPoint::Shortcut, Commands::Authority::Local});
}
} // namespace Luminumbra::Client::Debug
