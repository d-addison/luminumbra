#pragma once

#include "../core/CommandRegistry.h"
#include "../core/ComponentRegistry.h"
#include "../core/DeterministicRng.h"
#include "../core/ModuleRegistry.h"

#include <cstddef>
#include <cstdint>
#include <entt/entity/fwd.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::World {
struct GrownChange;
}

namespace Luminumbra::world {

class GameSession;

// The stable identities of everything in the session's world now, ascending: plants,
// creatures and ground objects. Simulation thread only.
[[nodiscard]] std::vector<std::uint64_t> LivingEntities(const GameSession& session);

// Thrown by a module task or a queued command when the host cannot go on, for example
// because it is out of memory. The session stops for good and reports the message through
// GetRegionSchedulerFault, with and without active regions. Do not throw it for an error
// that every peer sees in the same way.
class SessionFault : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct SessionTaskContext {
    GameSession& session;
    // The registry used by the core tasks of this phase. With active regions, Growth,
    // Ecology and Wildlife work on a staged copy that Publication commits, and that copy
    // is empty when no region is due. Do not keep the reference after the task returns.
    entt::registry& registry;
    std::uint64_t tick = 0;
    double fixed_dt = 0.0;
    // The owner that registered this task.
    std::string_view module;
    std::uint64_t world_seed = 0;
    // For find_service. Declare the service in requires_services.
    const ModuleRegistry& modules;

    // A stream that depends only on the world seed, module, stream name, entity and tick. It
    // needs no saved state, and other modules or the task order cannot change its values.
    [[nodiscard]] luminumbra::core::DeterministicRng Random(std::string_view stream,
                                                            std::uint64_t entity_id = 0) const {
        return luminumbra::core::DeterministicRng::for_module(
            world_seed, module, stream, entity_id, tick);
    }
};

// Runs once per fixed tick on the simulation thread. The task must be deterministic, must
// not advance or replace the session, and must treat its state as simulation authority.
struct SessionTask {
    // Unique within the session. Ready tasks in one phase run in ascending ASCII id order.
    std::string id;
    // Activation, Admission, Agents, Creatures, Fields, Growth, Ecology, Wildlife,
    // Behaviour, Publication or Completion. The other phases do not run on every tick.
    std::string phase;
    // Task ids, core or module, in the same phase or an earlier one.
    std::vector<std::string> after = {};
    // Task ids, core or module, in the same phase or a later one.
    std::vector<std::string> before = {};
    void* state = nullptr;
    void (*run)(void*, const SessionTaskContext&) = nullptr;
};

// Carries the simulation state behind one module through a runtime checkpoint. Both
// callbacks run on the simulation thread at a tick boundary and must not touch the session.
struct SessionModuleState {
    static constexpr std::size_t kMaxBytes = 4u * 1024u * 1024u;
    // Changes whenever the bytes change meaning. Restore refuses any other version.
    std::uint32_t version = 0;
    // At most kMaxBytes. Longer input is refused before restore is called.
    std::size_t max_bytes = 0;
    void* state = nullptr;
    // Writes one canonical encoding: equal state must give equal bytes.
    bool (*capture)(const void*, std::string&) = nullptr;
    // The bytes are untrusted. Refuse them instead of repairing them.
    bool (*restore)(void*, std::string_view) = nullptr;
};

// Everything one owner adds to a session. Callback state must outlive the registration.
struct SessionModule {
    std::vector<SessionTask> tasks = {};
    std::vector<Commands::Definition> commands = {};
    // A session whose module has tasks but no codec refuses runtime checkpoints. A module
    // may consist of a codec alone.
    std::optional<SessionModuleState> checkpoint = {};
    ModuleVersion version = {};
    // Services this module offers. The start hook may publish an instance for each one.
    std::vector<std::string> provides = {};
    std::vector<std::string> requires_services = {};
    std::vector<ModuleRequirement> requires_modules = {};
    void* state = nullptr;
    // Runs once during registration, after everything this module needs has started. Return
    // false to refuse, after releasing what the hook itself acquired. The session must not
    // tick or change its modules inside a hook.
    bool (*start)(void*, GameSession&, ModuleRegistry&) noexcept = nullptr;
    // Runs once, on unregistration or first thing when a host destroys the session. The
    // world object still exists then, but a client has already cleared its chunks. Modules
    // stop in the reverse of the order in which they started.
    void (*stop)(void*, GameSession&) noexcept = nullptr;
    // Entity components to carry in saves, checkpoints and replication. Register before a
    // world opens: a save that holds a required component refuses to open without it, and a
    // world cannot be saved over such a save after its module has left.
    // LimitExceeded if the sizes that they and all registered components state go over
    // ComponentRegistry::kMaxBytes. With a script package, every component must state one.
    std::vector<ComponentCodec> components = {};
    // Set this if every peer needs the same content, as for a package that players install.
    // It covers that content, and joins compare it. Zero for a module that the build fixes.
    std::uint64_t content_digest = 0;
    // By default a task may write plant components directly. Opt in only if every plant
    // edit uses registry signals (including patch for in-place writes), or there are none.
    bool reports_plant_edits = false;
    // Discard derived collision state before the next consumer or checkpoint. Owner thread.
    void (*grown_changed)(void*, const World::GrownChange&) noexcept = nullptr;
};

enum class SessionModuleResult {
    Ok,
    // A simulation tick or command callback is running, or a background save or world
    // preparation still uses the module's components. Try again later.
    Busy,
    InvalidModule,
    DuplicateModule,
    InvalidTask,
    DuplicateTask,
    UnknownPhase,
    // Also refuses an unload while another module still orders itself around this one,
    // requires it or requires one of its services.
    MissingDependency,
    LaterPhaseDependency,
    Cycle,
    LimitExceeded,
    InvalidCommand,
    // A required module or service is not registered.
    MissingModule,
    MissingService,
    DuplicateService,
    IncompatibleVersion,
    StartFailed,
    InvalidComponent,
    // Another module already owns this component id.
    DuplicateComponent,
};

// What a session offers to code that loads modules into it.
class SessionModuleHost {
public:
    [[nodiscard]] virtual SessionModuleResult RegisterModule(std::string_view owner,
                                                             SessionModule module) = 0;
    [[nodiscard]] virtual SessionModuleResult UnregisterModule(std::string_view owner) = 0;
    [[nodiscard]] virtual const ComponentRegistry& RegisteredComponents() const = 0;

protected:
    SessionModuleHost() = default;
    SessionModuleHost(const SessionModuleHost&) = default;
    SessionModuleHost& operator=(const SessionModuleHost&) = default;
    ~SessionModuleHost() = default;
};

} // namespace Luminumbra::world
