#pragma once

#include "core/CommandRegistry.h"
#include "debug/DeveloperWidgetRegistry.h"

#include <variant>

namespace Luminumbra::Client::Debug {
enum class ArgumentType {
    Bool,
    Float,
    Enum,
    String,
    WidgetId,
    ActionId,
    KeyChord
};
using CommandValue = std::variant<bool, float, std::string, KeyChord>;
struct CommandArgument {
    std::string name;
    ArgumentType type;
    bool optional = false;
    std::vector<std::string> values = {};
    float minimum = 0;
    float maximum = 16;
    std::function<std::vector<std::string>()> suggestions = {};
};
struct CommandResult {
    bool success = true;
    std::string message = {};
    Commands::Status status = success ? Commands::Status::Ok : Commands::Status::Failed;
    bool operator==(const CommandResult&) const = default;
};
using CommandArguments = std::vector<CommandValue>;
struct CommandDef {
    std::string name;
    std::string description;
    std::vector<CommandArgument> arguments = {};
    AvailabilityFn available = {};
    std::function<CommandResult(const CommandArguments&)> execute;
    Commands::Permission permission = Commands::Permission::Modify;
};
class DeveloperCommandRegistry {
public:
    static constexpr std::size_t kInputLimit = Commands::Registry::MaxInput;
    DeveloperCommandRegistry(DeveloperWidgetRegistry& widgets, DeveloperBindings& bindings);
    DeveloperCommandRegistry(const DeveloperCommandRegistry&) = delete;
    DeveloperCommandRegistry& operator=(const DeveloperCommandRegistry&) = delete;
    DeveloperCommandRegistry(DeveloperCommandRegistry&&) = delete;
    DeveloperCommandRegistry& operator=(DeveloperCommandRegistry&&) = delete;
    bool Register(CommandDef def);
    // Restricted to portable arguments without client lookups.
    bool RegisterLocal(CommandDef def);
    const Commands::Registry& LocalCommands() const;
    void Seal();
    const std::vector<CommandDef>& List() const;
    CommandResult Dispatch(const std::string& name,
                           const std::vector<std::string>& arguments = {},
                           Commands::Context context = {Commands::EntryPoint::Panel,
                                                        Commands::Authority::Local}) const;
    CommandResult Submit(const std::string& line) const;
    // Sorted whole-line replacements for the text before the caret.
    std::vector<std::string> Complete(std::string_view prefix) const;
    std::string Help(const std::string& name = {}, bool query_availability = true) const;
    // Shortcuts and buttons dispatch through the same validated path as text submissions.
    bool BindAction(const std::string& id,
                    const std::string& command,
                    std::vector<std::string> arguments = {});
    CommandResult InvokeAction(const std::string& id) const;

private:
    DeveloperWidgetRegistry& m_widgets;
    DeveloperBindings& m_bindings;
    std::vector<CommandDef> m_commands;
    // Stable callback state; the registry and its borrowed host callbacks share a lifetime.
    struct CommandAdapter {
        const CommandDef& command;
        const DeveloperWidgetRegistry& widgets;
        const DeveloperBindings& bindings;
        static Commands::Availability Available(void* state);
        static Commands::Result Execute(void* state, const Commands::Invocation& invocation);
    };
    std::deque<CommandAdapter> m_adapters;
    mutable Commands::Registry m_localRegistry;
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> m_actions;
    bool m_sealed = false;
};
} // namespace Luminumbra::Client::Debug
