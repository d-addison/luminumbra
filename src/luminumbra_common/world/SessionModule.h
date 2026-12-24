#pragma once

#include "../core/CommandRegistry.h"

#include <cstddef>
#include <cstdint>
#include <entt/entity/fwd.hpp>
#include <optional>
#include <string>
#include <string_view>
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
