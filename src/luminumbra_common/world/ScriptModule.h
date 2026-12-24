#pragma once

#include "../core/DeclaredComponent.h"
#include "../scripting/BoundedScript.h"
#include "SessionModule.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

// A function that runs once per tick, called with the tick. `phase`, `after` and `before`
// mean the same as in SessionTask. The task id is "<package>.<script>".
struct ScriptTask {
    std::string phase;
    std::string function;
    std::vector<std::string> after = {};
    std::vector<std::string> before = {};
};

struct ScriptCommandArgument {
    std::string name;
    std::int64_t minimum = 0;
    std::int64_t maximum = ComponentDeclaration::kMaxValue;
};

// An authoritative command. The function is called with the tick and then the arguments,
// which are whole numbers. A string that it returns becomes the command's message.
struct ScriptCommand {
    std::string name;
    std::string description;
    std::string function;
    std::vector<ScriptCommandArgument> arguments = {};
};

struct PackageScript {
    // Unique in its package: [a-z0-9_.:-].
    std::string id;
    scripting::BoundedScriptProgram program;
    // At most one, so that one failure drops everything the script did in that tick.
    std::optional<ScriptTask> task = {};
    std::vector<ScriptCommand> commands = {};
};

struct ScriptPackage {
    // [a-z0-9_.:-].
    std::string id;
    std::string version = {};
    // The only simulation values that its scripts can read or change.
    std::vector<ComponentDeclaration> components = {};
    std::vector<PackageScript> scripts = {};
    // For each call.
    scripting::BoundedScriptLimits limits = {};
};

// Runs one package's scripts as a session module. Each call works on a staged copy, and its
// changes reach the simulation only if it succeeds. A host fault throws SessionFault.
class ScriptModule {
public:
    // A script whose task fails in this many ticks in a row no longer runs. Part of the
    // simulation rules.
    static constexpr std::uint32_t kFailureLimit = 5;
    // A script gets the tick as well.
    static constexpr std::size_t kMaxCommandArguments = 15;

    // Returns nothing and sets `error` if the package contradicts itself. The session checks
    // names, phases and ordering at registration.
    [[nodiscard]] static std::unique_ptr<ScriptModule> Create(ScriptPackage package,
                                                              std::string& error);
    // The registration holds this address.
    ScriptModule(const ScriptModule&) = delete;
    ScriptModule& operator=(const ScriptModule&) = delete;

    [[nodiscard]] const std::string& id() const noexcept {
        return m_id;
    }
    // For GameSession::RegisterModule, with id() as the owner. Keep this object, and use it
    // in one session at a time, while it is registered.
    [[nodiscard]] SessionModule Module();

    // SHA-256 of everything in the package that can change the simulation, as lower-case hex.
    // Formatting and key order in the package's JSON files do not count.
    [[nodiscard]] const std::string& content_hash() const noexcept {
        return m_content_hash;
    }
    // Its first 64 bits, which joining peers compare. Never zero.
    [[nodiscard]] std::uint64_t content_digest() const noexcept;
    // Every session component that Module() registers, in id order.
    [[nodiscard]] std::vector<std::string> component_ids() const;
    // The most that a save can need for this package's components.
    [[nodiscard]] std::size_t max_saved_bytes() const noexcept;

    // nullptr if the package does not declare it.
    [[nodiscard]] DeclaredComponent* Component(std::string_view id) noexcept;
    // Ticks in a row in which the script's task failed. Zero for an unknown script.
    [[nodiscard]] std::uint32_t Failures(std::string_view script) const noexcept;
    [[nodiscard]] bool Disabled(std::string_view script) const noexcept {
        return Failures(script) >= kFailureLimit;
    }

private:
    struct Script {
        ScriptModule* module = nullptr;
        PackageScript content;
        // Hashed, saved and replicated. The script is disabled at kFailureLimit.
        std::uint32_t failures = 0;
    };
    struct Command {
        Script* script = nullptr;
        ScriptCommand content;
    };

    explicit ScriptModule(ScriptPackage package);

    [[nodiscard]] bool HasTasks() const noexcept;

    [[nodiscard]] scripting::BoundedScriptResult Run(const Script& script,
                                                     const std::string& function,
                                                     std::span<const std::int64_t> arguments,
                                                     const GameSession& session) const;
    static void RunTask(void* state, const SessionTaskContext& context);
    static Commands::Availability CommandAvailable(void* state);
    static Commands::Result RunCommand(void* state, const Commands::Invocation& invocation);

    [[nodiscard]] ComponentCodec FailureCodec();
    static bool
    EncodeFailures(const void* state, const entt::registry&, std::vector<ComponentRecord>& out);
    static bool ValidateFailures(const void* state,
                                 std::span<const ComponentRecord> records,
                                 std::string& reason);
    static void
    DecodeFailures(void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept;

    std::string m_id;
    std::string m_content_hash;
    scripting::BoundedScriptLimits m_limits;
    std::vector<std::unique_ptr<DeclaredComponent>> m_components;
    // Ascending by id. Neither vector changes after construction, so addresses stay valid.
    std::vector<Script> m_scripts;
    std::vector<Command> m_commands;
    // Set while the module is registered.
    const GameSession* m_session = nullptr;
};

} // namespace Luminumbra::world
