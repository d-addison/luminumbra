#include "CommandRegistry.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <sstream>
#include <utility>

namespace Luminumbra::Commands {
namespace {
// A pending entry whose module unloaded before the tick.
constexpr std::size_t kCancelled = std::numeric_limits<std::size_t>::max();

bool ValidModule(std::string_view module) {
    return !module.empty() && module.size() <= Registry::MaxModuleName &&
           std::all_of(module.begin(), module.end(), [](char character) {
               return (character >= 'a' && character <= 'z') ||
                      (character >= 'A' && character <= 'Z') ||
                      (character >= '0' && character <= '9') || character == '_' ||
                      character == '.' || character == ':' || character == '-';
           });
}
bool ValidName(std::string_view name, bool namespaced) {
    if (name.empty() || name.size() > Registry::MaxName || name.front() == '.' ||
        name.back() == '.' || name.find("..") != std::string_view::npos ||
        (namespaced && name.find('.') == std::string_view::npos)) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char character) {
        return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
               (character >= '0' && character <= '9') || character == '.' || character == '_' ||
               character == '-';
    });
}
bool ValidText(std::string_view text) {
    return text.size() <= Registry::MaxInput &&
           text.find_first_of("\r\n\0", 0, 3) == std::string_view::npos;
}
bool ValidArgument(const Argument& argument) {
    if (!ValidName(argument.name, false) || argument.choices.size() > Registry::MaxChoices) {
        return false;
    }
    switch (argument.type) {
        case ArgumentType::Float:
            return argument.choices.empty() && std::isfinite(argument.minimum) &&
                   std::isfinite(argument.maximum) && argument.minimum <= argument.maximum;
        case ArgumentType::Enum:
            return !argument.choices.empty() &&
                   std::all_of(argument.choices.begin(), argument.choices.end(), [](const auto& v) {
                       return !v.empty() && ValidText(v);
                   });
        case ArgumentType::Bool:
        case ArgumentType::String:
            return argument.choices.empty();
    }
    return false;
}
Result BoundedResult(const Definition& definition, Result result) {
    const auto limit = definition.extended_output ? Registry::MaxOutput : Registry::MaxInput;
    if (result.message.size() > limit) {
        result.message = result.message.substr(0, limit);
    }
    return result;
}
Result Parse(const Argument& argument, const std::string& text, std::vector<Value>& values) {
    switch (argument.type) {
        case ArgumentType::Bool:
            if (text != "true" && text != "false") {
                return {Status::InvalidInput, "Expected true or false"};
            }
            values.emplace_back(text == "true");
            break;
        case ArgumentType::Float: {
            float number = 0;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
                !std::isfinite(number) || number < argument.minimum || number > argument.maximum) {
                return {Status::InvalidInput, "Invalid finite float: " + argument.name};
            }
            values.emplace_back(number);
            break;
        }
        case ArgumentType::Enum:
            if (std::find(argument.choices.begin(), argument.choices.end(), text) ==
                argument.choices.end()) {
                return {Status::InvalidInput, "Unknown " + argument.name + ": " + text};
            }
            values.emplace_back(text);
            break;
        case ArgumentType::String:
            values.emplace_back(text);
            break;
    }
    return {};
}
std::string Usage(const Definition& definition) {
    std::ostringstream out;
    out << definition.name;
    for (const auto& argument : definition.arguments) {
        out << ' ' << (argument.optional ? '[' : '<') << argument.name << ':';
        switch (argument.type) {
            case ArgumentType::Bool:
                out << "true|false";
                break;
            case ArgumentType::Float:
                out << "float " << argument.minimum << ".." << argument.maximum;
                break;
            case ArgumentType::Enum:
                for (const auto& choice : argument.choices) {
                    out << choice << '|';
                }
                break;
            case ArgumentType::String:
                out << "string";
                break;
        }
        out << (argument.optional ? ']' : '>');
    }
    out << " — " << definition.description;
    return out.str();
}
} // namespace

Result Registry::CheckAvailability(const Definition& definition) const {
    if (definition.available) {
        const CallbackScope scope(m_callbacks);
        const auto availability = definition.available(definition.state);
        if (!availability.available) {
            return {Status::Unavailable,
                    availability.reason.empty() ? "Command unavailable"
                                                : availability.reason.substr(0, MaxInput)};
        }
    }
    return {};
}
std::string Registry::Unavailability(const Definition& definition) const {
    const auto availability = CheckAvailability(definition);
    return availability.status == Status::Ok ? std::string{}
                                             : " (unavailable: " + availability.message + ')';
}
bool Registry::Valid(const Definition& definition) const {
    if (m_definitions.size() == MaxCommands || !definition.execute ||
        !ValidName(definition.name, true) || !ValidText(definition.description) ||
        (definition.permission != Permission::Modify &&
         (definition.permission != Permission::ReadOnly ||
          definition.authority != Authority::Local)) ||
        definition.arguments.size() > MaxArguments || Find(definition.name) ||
        (definition.authority != Authority::Local &&
         definition.authority != Authority::Authoritative)) {
        return false;
    }
    std::size_t bytes = definition.name.size() + definition.description.size();
    if (bytes > MaxInput) {
        return false;
    }
    std::vector<std::string_view> names;
    bool optional = false;
    for (const auto& argument : definition.arguments) {
        if (!ValidArgument(argument) || (optional && !argument.optional) ||
            std::find(names.begin(), names.end(), argument.name) != names.end()) {
            return false;
        }
        if (argument.name.size() > MaxInput - bytes) {
            return false;
        }
        names.emplace_back(argument.name);
        bytes += argument.name.size();
        std::vector<std::string_view> choices;
        for (const auto& choice : argument.choices) {
            if (choice.size() > MaxInput - bytes ||
                std::find(choices.begin(), choices.end(), choice) != choices.end()) {
                return false;
            }
            choices.emplace_back(choice);
            bytes += choice.size();
        }
        optional |= argument.optional;
    }
    return true;
}
bool Registry::Register(const Definition& definition) {
    if (m_sealed || !Valid(definition)) {
        return false;
    }
    m_owners.emplace_back();
    m_definitions.push_back(definition);
    return true;
}
bool Registry::RegisterForModule(std::string_view module, std::span<const Definition> definitions) {
    if (m_callbacks != 0 || !ValidModule(module) || definitions.empty() ||
        std::find(m_owners.begin(), m_owners.end(), module) != m_owners.end()) {
        return false;
    }
    // Append as we go so that Valid sees duplicates inside the batch and the total limit.
    const auto previous = m_definitions.size();
    for (const auto& definition : definitions) {
        if (!Valid(definition)) {
            m_definitions.resize(previous);
            m_owners.resize(previous);
            return false;
        }
        m_owners.emplace_back(module);
        m_definitions.push_back(definition);
    }
    return true;
}
bool Registry::UnregisterModule(std::string_view module) {
    if (m_callbacks != 0 || module.empty()) {
        return false;
    }
    std::vector<std::size_t> remap(m_definitions.size(), kCancelled);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < m_definitions.size(); ++i) {
        if (m_owners[i] == module) {
            continue;
        }
        remap[i] = kept;
        if (kept != i) {
            m_definitions[kept] = std::move(m_definitions[i]);
            m_owners[kept] = std::move(m_owners[i]);
        }
        ++kept;
    }
    m_definitions.resize(kept);
    m_owners.resize(kept);
    for (auto& pending : m_pending) {
        if (pending.definition != kCancelled) {
            pending.definition = remap[pending.definition];
        }
    }
    return true;
}
void Registry::Seal() {
    m_sealed = true;
}
bool Registry::SealForTicks(std::uint64_t completed_tick) {
    if (m_sealed || completed_tick == std::numeric_limits<std::uint64_t>::max()) {
        return false;
    }
    m_completedTick = completed_tick;
    m_ticksEnabled = true;
    m_tickHost = true;
    Seal();
    return true;
}
std::size_t Registry::PendingCount() const {
    return m_pending.size();
}
std::uint64_t Registry::CompletedTick() const {
    return m_completedTick;
}
bool Registry::InCallback() const {
    return m_callbacks != 0;
}
TickResults Registry::RestartTicks(std::uint64_t completed_tick) {
    if (!m_tickHost || m_callbacks != 0 ||
        completed_tick == std::numeric_limits<std::uint64_t>::max()) {
        return {};
    }
    TickResults batch;
    batch.entries.reserve(m_pending.size());
    for (auto& pending : m_pending) {
        batch.entries.push_back({std::move(pending.name),
                                 std::move(pending.arguments),
                                 pending.context,
                                 {Status::Unavailable, "World changed before execution"}});
    }
    m_pending.clear();
    m_completedTick = completed_tick;
    m_ticksEnabled = true;
    batch.accepted = true;
    return batch;
}
TickResults Registry::ApplyTick(std::uint64_t tick) {
    return ApplyTick(tick, {});
}
TickResults Registry::ApplyTick(std::uint64_t tick,
                                const std::function<bool(std::uint64_t)>& active) {
    if (!m_ticksEnabled || m_callbacks != 0 || tick == 0 || tick != m_completedTick + 1) {
        return {};
    }
    TickResults batch;
    batch.entries.reserve(m_pending.size());
    for (auto& pending : m_pending) {
        Result result{Status::Unavailable, "Command module unloaded"};
        if (pending.context.actor && (!active || !active(pending.context.actor))) {
            result = {Status::Unavailable, "The player can no longer act"};
        } else if (pending.definition != kCancelled) {
            const auto& definition = m_definitions[pending.definition];
            result = CheckAvailability(definition);
            if (result.status == Status::Ok) {
                const CallbackScope scope(m_callbacks);
                result = BoundedResult(
                    definition,
                    definition.execute(definition.state, {pending.values, pending.context, tick}));
            }
        }
        result.tick = tick;
        batch.entries.push_back({std::move(pending.name),
                                 std::move(pending.arguments),
                                 pending.context,
                                 std::move(result)});
    }
    m_pending.clear();
    m_completedTick = tick;
    m_ticksEnabled = tick != std::numeric_limits<std::uint64_t>::max();
    batch.accepted = true;
    return batch;
}
const Definition* Registry::Find(std::string_view name) const {
    const auto found = std::find_if(m_definitions.begin(),
                                    m_definitions.end(),
                                    [&](const auto& def) { return def.name == name; });
    return found == m_definitions.end() ? nullptr : &*found;
}
Result Registry::Execute(const Definition& definition,
                         const std::vector<std::string>& arguments,
                         Context context) {
    const auto required =
        static_cast<std::size_t>(std::count_if(definition.arguments.begin(),
                                               definition.arguments.end(),
                                               [](const auto& arg) { return !arg.optional; }));
    if (arguments.size() < required || arguments.size() > definition.arguments.size()) {
        return {Status::InvalidInput, "Invalid arity: " + definition.name};
    }
    std::vector<Value> values;
    values.reserve(arguments.size());
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const auto result = Parse(definition.arguments[i], arguments[i], values);
        if (result.status != Status::Ok) {
            return result;
        }
    }
    if (context.authority != definition.authority ||
        (context.permission != Permission::Modify &&
         (context.permission != Permission::ReadOnly ||
          definition.permission != Permission::ReadOnly)) ||
        (context.entry != EntryPoint::Console && context.entry != EntryPoint::Panel &&
         context.entry != EntryPoint::Shortcut && context.entry != EntryPoint::Headless)) {
        return {Status::Denied, "Command not permitted in this context"};
    }
    if (definition.authority == Authority::Authoritative) {
        if (!m_ticksEnabled) {
            return {Status::Denied, "Authoritative execution requires a tick host"};
        }
        // The queue may be executing. A callback cannot extend it.
        if (m_callbacks != 0) {
            return {Status::Unavailable, "Command queue is executing"};
        }
        if (m_pending.size() == MaxPending) {
            return {Status::Unavailable, "Command queue full"};
        }
    }
    auto availability = CheckAvailability(definition);
    if (availability.status != Status::Ok) {
        return availability;
    }
    if (definition.authority == Authority::Local) {
        const CallbackScope scope(m_callbacks);
        return definition.execute(definition.state, {values, context});
    }
    const auto index = static_cast<std::size_t>(&definition - m_definitions.data());
    m_pending.push_back({index, definition.name, arguments, std::move(values), context});
    return {Status::Queued, "Queued", m_completedTick + 1};
}
Result Registry::Dispatch(std::string_view name,
                          const std::vector<std::string>& arguments,
                          Context context) {
    if (!m_sealed) {
        return {Status::Denied, "Command registry is not sealed"};
    }
    if (name.size() > MaxName || arguments.size() > MaxArguments || !ValidText(name)) {
        return {Status::InvalidInput, "Command input exceeds limits"};
    }
    std::size_t bytes = name.size();
    for (const auto& argument : arguments) {
        if (bytes == MaxInput || argument.size() > MaxInput - bytes - 1 || !ValidText(argument)) {
            return {Status::InvalidInput, "Command input exceeds limits"};
        }
        bytes += argument.size() + 1;
    }
    const auto* definition = Find(name);
    if (!definition) {
        return {Status::UnknownCommand, "Unknown command: " + std::string(name)};
    }
    auto result = BoundedResult(*definition, Execute(*definition, arguments, context));
    // Replay may borrow the oldest entry. Finish copying before evicting it.
    HistoryEntry entry{definition->name,
                       arguments,
                       context,
                       {result.status, result.message.substr(0, MaxInput), result.tick}};
    if (m_history.size() == MaxHistory) {
        m_history.pop_front();
    }
    m_history.push_back(std::move(entry));
    return result;
}
Result Registry::Tokenize(std::string_view line, std::vector<std::string>& tokens) {
    tokens.clear();
    // Spaced client aliases may have one word per namespace component.
    constexpr std::size_t max_tokens = MaxName / 2 + MaxArguments;
    if (!ValidText(line)) {
        return {Status::InvalidInput, "Submit one command line of at most 4 KiB"};
    }
    std::string token;
    bool quoted = false;
    bool started = false;
    bool escape = false;
    for (const char character : line) {
        if (escape) {
            if (character != '"' && character != '\\') {
                return {Status::InvalidInput, "Invalid escape"};
            }
            token += character;
            escape = false;
        } else if (character == '\\' && quoted) {
            escape = true;
        } else if (character == '"') {
            quoted = !quoted;
            started = true;
        } else if ((character == ' ' || character == '\t') && !quoted) {
            if (started) {
                if (tokens.size() == max_tokens) {
                    return {Status::InvalidInput, "Too many arguments"};
                }
                tokens.push_back(std::move(token));
                token.clear();
                started = false;
            }
        } else {
            token += character;
            started = true;
        }
    }
    if (quoted || escape) {
        return {Status::InvalidInput, "Unterminated quoted argument"};
    }
    if (started) {
        if (tokens.size() == max_tokens) {
            return {Status::InvalidInput, "Too many arguments"};
        }
        tokens.push_back(std::move(token));
    }
    return {};
}
Result Registry::Submit(std::string_view line, Context context) {
    std::vector<std::string> tokens;
    const auto parsed = Tokenize(line, tokens);
    if (parsed.status != Status::Ok) {
        return parsed;
    }
    if (tokens.empty()) {
        return {};
    }
    return Dispatch(tokens.front(), {tokens.begin() + 1, tokens.end()}, context);
}
std::string Registry::Help(std::string_view name) const {
    const auto* definition = Find(name);
    if (!definition) {
        return {};
    }
    if (definition->authority == Authority::Authoritative && !m_ticksEnabled) {
        return Usage(*definition) + " (unavailable: Authoritative execution is unavailable)";
    }
    return Usage(*definition) + Unavailability(*definition);
}
std::string Registry::Help(std::string_view name, bool query_availability) const {
    const auto* definition = Find(name);
    if (!definition) {
        return {};
    }
    auto help = Usage(*definition);
    help += definition->authority == Authority::Local ? " (local" : " (authoritative";
    help += definition->permission == Permission::ReadOnly ? ", read-only)" : ", modify)";
    if (definition->authority == Authority::Authoritative && !m_ticksEnabled) {
        help += " (unavailable: Authoritative execution requires a tick host)";
    } else if (query_availability) {
        help += Unavailability(*definition);
    }
    return help;
}
std::vector<std::string> Registry::Complete(std::string_view prefix) const {
    std::vector<std::string> matches;
    if (prefix.size() > MaxName) {
        return matches;
    }
    for (const auto& definition : m_definitions) {
        if (definition.name.starts_with(prefix)) {
            matches.push_back(definition.name);
        }
    }
    std::sort(matches.begin(), matches.end());
    return matches;
}
std::vector<std::string> Registry::CompleteArgument(std::string_view name,
                                                    std::size_t index,
                                                    std::string_view prefix) const {
    const auto* definition = Find(name);
    if (!definition || index >= definition->arguments.size() || !ValidText(prefix)) {
        return {};
    }
    const auto& argument = definition->arguments[index];
    auto matches = argument.choices;
    if (argument.type == ArgumentType::Bool) {
        matches = {"false", "true"};
    }
    std::erase_if(matches, [&](const auto& choice) { return !choice.starts_with(prefix); });
    std::sort(matches.begin(), matches.end());
    return matches;
}
const std::deque<HistoryEntry>& Registry::History() const {
    return m_history;
}
} // namespace Luminumbra::Commands
