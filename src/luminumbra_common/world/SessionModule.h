#pragma once

#include "../core/CommandRegistry.h"

#include <cstddef>
#include <cstdint>
#include <entt/entity/fwd.hpp>
#include <string>
#include <vector>

namespace Luminumbra::world {

class GameSession;

struct SessionTaskContext {
    GameSession& session;
    // The registry used by the core tasks of this phase. With active regions, Growth,
    // Ecology and Wildlife work on a staged copy that Publication commits, and that copy
    // is empty when no region is due. Do not keep the reference after the task returns.
    entt::registry& registry;
    std::uint64_t tick = 0;
    double fixed_dt = 0.0;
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

// Everything one owner adds to a session. Callback state must outlive the registration.
struct SessionModule {
    std::vector<SessionTask> tasks = {};
    std::vector<Commands::Definition> commands = {};
};

enum class SessionModuleResult {
    Ok,
    // A simulation tick or command callback is running.
    Busy,
    InvalidModule,
    DuplicateModule,
    InvalidTask,
    DuplicateTask,
    UnknownPhase,
    // Also refuses an unload while another module still orders itself around this one.
    MissingDependency,
    LaterPhaseDependency,
    Cycle,
    LimitExceeded,
    InvalidCommand,
};

} // namespace Luminumbra::world
