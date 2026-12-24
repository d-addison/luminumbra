#include "ScriptModule.h"

#include "../core/IntegerPrimitives.h"
#include "../core/Log.h"
#include "../scripting/StagedComponents.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <exception>
#include <utility>

namespace Luminumbra::world {
namespace {

constexpr std::string_view kFailureComponent = ".script-failures";

bool ValidName(std::string_view name) {
    return !name.empty() && name.size() <= Commands::Registry::MaxModuleName &&
           std::ranges::all_of(name, [](char value) {
               return (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') ||
                      value == '_' || value == '.' || value == ':' || value == '-';
           });
}

std::string CheckCommand(const ScriptCommand& command) {
    if (command.function.empty()) {
        return "command '" + command.name + "' names no function";
    }
    if (command.arguments.size() > ScriptModule::kMaxCommandArguments) {
        return "command '" + command.name + "' has too many arguments";
    }
    for (const ScriptCommandArgument& argument : command.arguments) {
        if (argument.minimum > argument.maximum ||
            argument.minimum < -ComponentDeclaration::kMaxValue ||
            argument.maximum > ComponentDeclaration::kMaxValue) {
            return "command '" + command.name + "' has a bad range for '" + argument.name + "'";
        }
    }
    return {};
}

std::string CheckPackage(const ScriptPackage& package) {
    if (!ValidName(package.id)) {
        return "a package id must be 1 to 80 characters from [a-z0-9_.:-]";
    }
    if (package.limits.steps == 0 ||
        package.limits.allocation_bytes < scripting::kMinBoundedScriptAllocationBytes ||
        package.limits.allocation_bytes > scripting::kMaxBoundedScriptAllocationBytes) {
        return "the script limits are out of range";
    }
    for (std::size_t index = 0; index < package.scripts.size(); ++index) {
        const PackageScript& script = package.scripts[index];
        if (!ValidName(script.id)) {
            return "a script id must be 1 to 80 characters from [a-z0-9_.:-]";
        }
        if (index != 0 && package.scripts[index - 1].id == script.id) {
            return "script '" + script.id + "' appears twice";
        }
        if (script.task && script.task->function.empty()) {
            return "the task of script '" + script.id + "' names no function";
        }
        for (const ScriptCommand& command : script.commands) {
            if (std::string error = CheckCommand(command); !error.empty()) {
                return error;
            }
        }
    }
    return {};
}

std::string EncodeCount(std::uint32_t count) {
    std::string bytes;
    for (int shift = 0; shift < 32; shift += 8) {
        bytes += static_cast<char>(static_cast<unsigned char>(count >> shift));
    }
    return bytes;
}

std::uint32_t DecodeCount(std::string_view bytes) noexcept {
    std::uint32_t count = 0;
    int shift = 0;
    for (const char value : bytes) {
        count |= static_cast<std::uint32_t>(static_cast<unsigned char>(value)) << shift;
        shift += 8;
    }
    return count;
}

} // namespace

std::unique_ptr<ScriptModule> ScriptModule::Create(ScriptPackage package, std::string& error) {
    std::ranges::sort(package.scripts, {}, &PackageScript::id);
    error = CheckPackage(package);
    if (!error.empty()) {
        error = "package '" + package.id + "': " + error;
        return nullptr;
    }
    return std::unique_ptr<ScriptModule>(new ScriptModule(std::move(package)));
}

ScriptModule::ScriptModule(ScriptPackage package)
    : m_id(std::move(package.id))
    , m_limits(package.limits) {
    for (ComponentDeclaration& component : package.components) {
        m_components.push_back(std::make_unique<DeclaredComponent>(std::move(component)));
    }
    std::size_t commands = 0;
    m_scripts.reserve(package.scripts.size());
    for (PackageScript& script : package.scripts) {
        commands += script.commands.size();
        m_scripts.push_back({this, std::move(script), 0});
    }
    m_commands.reserve(commands);
    for (Script& script : m_scripts) {
        for (const ScriptCommand& command : script.content.commands) {
            m_commands.push_back({&script, command});
        }
    }
}

SessionModule ScriptModule::Module() {
    SessionModule module;
    module.state = this;
    module.start = [](void* state, GameSession& session, ModuleRegistry&) noexcept {
        auto& self = *static_cast<ScriptModule*>(state);
        if (self.m_session != nullptr) {
            return false;
        }
        self.m_session = &session;
        return true;
    };
    module.stop = [](void* state, GameSession&) noexcept {
        static_cast<ScriptModule*>(state)->m_session = nullptr;
    };
    for (const auto& component : m_components) {
        module.components.push_back(component->Codec());
    }
    for (Script& script : m_scripts) {
        if (const auto& task = script.content.task) {
            module.tasks.push_back({m_id + "." + script.content.id,
                                    task->phase,
                                    task->after,
                                    task->before,
                                    &script,
                                    &ScriptModule::RunTask});
        }
    }
    for (Command& command : m_commands) {
        Commands::Definition definition;
        definition.name = command.content.name;
        definition.description = command.content.description;
        for (const ScriptCommandArgument& argument : command.content.arguments) {
            // A float argument could not hold every entity.
            definition.arguments.push_back({argument.name, Commands::ArgumentType::String});
        }
        definition.authority = Commands::Authority::Authoritative;
        definition.state = &command;
        definition.available = &ScriptModule::CommandAvailable;
        definition.execute = &ScriptModule::RunCommand;
        module.commands.push_back(std::move(definition));
    }
    if (!module.tasks.empty()) {
        module.components.push_back(FailureCodec());
        // The components hold all state, and a checkpoint carries those already. This only
        // tells the session that nothing is missing.
        module.checkpoint = SessionModuleState{1,
                                               1,
                                               this,
                                               [](const void*, std::string& bytes) {
                                                   bytes.clear();
                                                   return true;
                                               },
                                               [](void*, std::string_view bytes) {
                                                   return bytes.empty();
                                               }};
    }
    return module;
}

DeclaredComponent* ScriptModule::Component(std::string_view id) noexcept {
    const auto found = std::ranges::find_if(
        m_components, [&](const auto& component) { return component->declaration().id() == id; });
    return found == m_components.end() ? nullptr : found->get();
}

std::uint32_t ScriptModule::Failures(std::string_view script) const noexcept {
    const auto found = std::ranges::find_if(
        m_scripts, [&](const Script& candidate) { return candidate.content.id == script; });
    return found == m_scripts.end() ? 0 : found->failures;
}

scripting::BoundedScriptResult ScriptModule::Run(const Script& script,
                                                 const std::string& function,
                                                 std::span<const std::int64_t> arguments,
                                                 const GameSession& session) const {
    const auto fault = [&](std::string_view reason) {
        return SessionFault("Package '" + m_id + "', script '" + script.content.id +
                            "': " + std::string(reason));
    };
    try {
        // Read once per call, and only if the script asks.
        std::optional<std::vector<std::uint64_t>> living;
        scripting::StagedComponents staged(m_components, [&](std::uint64_t entity) {
            if (!living) {
                living = LivingEntities(session);
            }
            return std::ranges::binary_search(*living, entity);
        });
        auto result = script.content.program.Run(function, arguments, m_limits, staged);
        if (result.status == scripting::BoundedScriptStatus::HostFault) {
            throw fault(result.message);
        }
        if (result.status == scripting::BoundedScriptStatus::Succeeded) {
            staged.Apply();
        }
        return result;
    } catch (const SessionFault&) {
        throw;
    } catch (const std::exception& error) {
        throw fault(error.what());
    }
}

void ScriptModule::RunTask(void* state, const SessionTaskContext& context) {
    auto& script = *static_cast<Script*>(state);
    const auto& task = script.content.task;
    if (!task || script.failures >= kFailureLimit) {
        return;
    }
    const std::array arguments{static_cast<std::int64_t>(context.tick)};
    const auto result = script.module->Run(script, task->function, arguments, context.session);
    if (result.status == scripting::BoundedScriptStatus::Succeeded) {
        script.failures = 0;
        return;
    }
    ++script.failures;
    LUMINUMBRA_CORE_WARN("Package '{}', script '{}' failed at tick {} ({} of {} in a row): {}",
                         script.module->m_id,
                         script.content.id,
                         context.tick,
                         script.failures,
                         kFailureLimit,
                         result.message);
    if (script.failures == kFailureLimit) {
        LUMINUMBRA_CORE_ERROR(
            "Package '{}', script '{}' is now disabled", script.module->m_id, script.content.id);
    }
}

Commands::Availability ScriptModule::CommandAvailable(void* state) {
    const Script& script = *static_cast<const Command*>(state)->script;
    if (script.failures >= kFailureLimit) {
        return {false, "script '" + script.content.id + "' is disabled after repeated failures"};
    }
    return {};
}

Commands::Result ScriptModule::RunCommand(void* state, const Commands::Invocation& invocation) {
    const auto& command = *static_cast<const Command*>(state);
    const ScriptModule& module = *command.script->module;
    if (module.m_session == nullptr) {
        return {Commands::Status::Unavailable, "the package is not running", invocation.tick};
    }
    std::vector<std::int64_t> arguments{static_cast<std::int64_t>(invocation.tick)};
    for (std::size_t index = 0; index < command.content.arguments.size(); ++index) {
        const ScriptCommandArgument& rules = command.content.arguments[index];
        const auto* text = index < invocation.arguments.size()
                               ? std::get_if<std::string>(&invocation.arguments[index])
                               : nullptr;
        std::int64_t value = 0;
        bool valid = text != nullptr;
        if (valid) {
            const char* end = text->data() + text->size();
            const auto parsed = std::from_chars(text->data(), end, value);
            valid = parsed.ec == std::errc{} && parsed.ptr == end && value >= rules.minimum &&
                    value <= rules.maximum;
        }
        if (!valid) {
            return {Commands::Status::InvalidInput,
                    rules.name + " must be a whole number from " + std::to_string(rules.minimum) +
                        " to " + std::to_string(rules.maximum),
                    invocation.tick};
        }
        arguments.push_back(value);
    }
    // A failure here does not count toward kFailureLimit: a player who sends bad commands
    // must not be able to disable a script.
    auto result =
        module.Run(*command.script, command.content.function, arguments, *module.m_session);
    if (result.status != scripting::BoundedScriptStatus::Succeeded) {
        return {Commands::Status::Failed, std::move(result.message), invocation.tick};
    }
    auto* message = std::get_if<std::string>(&result.value);
    return {Commands::Status::Ok,
            message != nullptr ? std::move(*message) : std::string(),
            invocation.tick};
}

// One record for each script with failures. The record's entity is the script's position in
// id order, from 1, so no failures mean no bytes and an unchanged world hash.
ComponentCodec ScriptModule::FailureCodec() {
    std::string rules = EncodeCount(kFailureLimit);
    for (const Script& script : m_scripts) {
        rules += script.content.id;
        rules += '\n';
    }
    ComponentCodec codec;
    codec.id = m_id + std::string(kFailureComponent);
    codec.version =
        std::max(1u, Core::Fnv1a32(rules.data(), rules.size(), Core::kFnv1a32StandardBasis));
    codec.state = this;
    codec.encode = &ScriptModule::EncodeFailures;
    codec.validate_with_state = &ScriptModule::ValidateFailures;
    codec.decode = &ScriptModule::DecodeFailures;
    return codec;
}

bool ScriptModule::EncodeFailures(const void* state,
                                  const entt::registry&,
                                  std::vector<ComponentRecord>& out) {
    std::uint64_t position = 0;
    for (const Script& script : static_cast<const ScriptModule*>(state)->m_scripts) {
        ++position;
        if (script.failures != 0) {
            out.push_back({position, EncodeCount(script.failures)});
        }
    }
    return true;
}

bool ScriptModule::ValidateFailures(const void* state,
                                    std::span<const ComponentRecord> records,
                                    std::string& reason) {
    const auto& scripts = static_cast<const ScriptModule*>(state)->m_scripts;
    for (const ComponentRecord& record : records) {
        const bool known = record.entity >= 1 && record.entity <= scripts.size() &&
                           scripts[record.entity - 1].content.task.has_value();
        const std::uint32_t count = record.bytes.size() == 4 ? DecodeCount(record.bytes) : 0;
        if (!known || count == 0 || count > kFailureLimit) {
            reason = "a script failure count is not valid";
            return false;
        }
    }
    return true;
}

void ScriptModule::DecodeFailures(void* state,
                                  entt::registry&,
                                  std::span<const ComponentRecord> records) noexcept {
    auto& scripts = static_cast<ScriptModule*>(state)->m_scripts;
    for (Script& script : scripts) {
        script.failures = 0;
    }
    for (const ComponentRecord& record : records) {
        scripts[record.entity - 1].failures = DecodeCount(record.bytes);
    }
}

} // namespace Luminumbra::world
