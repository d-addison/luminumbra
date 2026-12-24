// Supported session interface for module tasks and authoritative commands.
#include "luminumbra_common/core/PhaseScheduler.h"
#include "luminumbra_common/simulation/SimulationEventBus.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/SessionModule.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {
namespace Commands = Luminumbra::Commands;
using Luminumbra::world::GameSession;
using Luminumbra::world::SessionModule;
using Luminumbra::world::SessionModuleResult;
using Luminumbra::world::SessionTask;
using Luminumbra::world::SessionTaskContext;

constexpr Commands::Context kAuthoritative{Commands::EntryPoint::Headless,
                                           Commands::Authority::Authoritative};

struct ScheduledTask {
    std::string phase;
    std::string id;
};

// Independent of the production graph: one tick of a default session without a world.
std::vector<ScheduledTask> CoreTick() {
    std::vector<ScheduledTask> order;
    const auto phase = [&](const char* name, std::initializer_list<const char*> ids) {
        for (const auto* id : ids)
            order.push_back({name, id});
    };
    phase("HostPhysics", {"host.physics"});
    phase("Activation", {"regions.sync", "regions.schedule"});
    phase("Ground", {"ground.objects"});
    phase("Admission", {"creatures.regions", "creatures.admit", "creatures.coarse"});
    phase("FieldPreparation", {"fields.prepare"});
    phase("Agents",
          {"agents.animation",
           "agents.instinct",
           "agents.perception",
           "agents.scent",
           "agents.locomotion"});
    phase("Creatures",
          {"creatures.brain",
           "creatures.seek_mates",
           "creatures.steering",
           "creatures.survival",
           "creatures.physics",
           "bodies.step",
           "creatures.mating"});
    phase("Climate", {"fields.wind", "fields.weather"});
    phase("Fields", {"fields.aether", "fields.energy"});
    phase("Foliage", {"foliage.prepare"});
    phase("Growth", {"plants.irrigation", "plants.soil", "plants.growth"});
    phase("Ecology", {"ecology.pollination", "ecology.disease", "ecology.crops"});
    phase(
        "Wildlife",
        {"ecology.fire", "ecology.grazing", "ecology.lifespan", "ecology.alarm", "ecology.decay"});
    phase("Behaviour",
          {"agents.circadian", "agents.territory", "agents.packs", "agents.migration"});
    phase("LiveEvents", {"events.live"});
    phase("Publication", {"regions.consumers", "foliage.publish"});
    phase("Completion",
          {"water.regional",
           "creatures.cleanup",
           "regions.complete",
           "fields.publish",
           "creatures.sync",
           "traces.advance",
           "terrain.destruction"});
    return order;
}

void InsertBefore(std::vector<ScheduledTask>& order, const std::string& next, ScheduledTask task) {
    const auto found = std::find_if(
        order.begin(), order.end(), [&](const auto& candidate) { return candidate.id == next; });
    ASSERT_NE(found, order.end()) << next;
    order.insert(found, std::move(task));
}

std::uint64_t TraceHash(const std::vector<ScheduledTask>& order, int ticks) {
    Luminumbra::ExecutionTrace trace;
    for (int tick = 0; tick < ticks; ++tick) {
        for (const auto& task : order)
            trace.record("phase", task.phase, task.id);
    }
    return trace.hash();
}

struct GameState {
    std::vector<std::uint64_t> task_ticks;
    std::vector<std::pair<std::uint64_t, float>> applied;
    float total = 0.0f;
};

void CountTask(void* state, const SessionTaskContext& context) {
    static_cast<GameState*>(state)->task_ticks.push_back(context.tick);
}

SessionTask Task(GameState& state,
                 std::string id,
                 std::string phase,
                 std::vector<std::string> after = {},
                 std::vector<std::string> before = {}) {
    return {
        std::move(id), std::move(phase), std::move(after), std::move(before), &state, CountTask};
}

Commands::Definition AddCommand(GameState& state, const std::string& name = "game.add") {
    Commands::Definition definition;
    definition.name = name;
    definition.description = "Add to the module total";
    definition.arguments = {{"amount", Commands::ArgumentType::Float, false, {}, 0, 16}};
    definition.authority = Commands::Authority::Authoritative;
    definition.state = &state;
    definition.execute = [](void* opaque, const Commands::Invocation& invocation) {
        auto& target = *static_cast<GameState*>(opaque);
        const auto amount = std::get<float>(invocation.arguments[0]);
        target.applied.emplace_back(invocation.tick, amount);
        target.total += amount;
        return Commands::Result{Commands::Status::Ok, "total " + std::to_string(target.total)};
    };
    return definition;
}

SessionModule TaskModule(SessionTask task) {
    SessionModule module;
    module.tasks.push_back(std::move(task));
    return module;
}

SessionModule CommandModule(GameState& state, const std::string& name = "game.add") {
    SessionModule module;
    module.commands.push_back(AddCommand(state, name));
    return module;
}

void Tick(GameSession& session, int count = 1) {
    for (int i = 0; i < count; ++i)
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
}

TEST(SessionModules, TasksJoinTheScheduleInDeclaredOrderAndLeaveOnUnload) {
    GameSession session;
    GameState state;
    SessionModule module;
    module.tasks.push_back(
        Task(state, "game.senses", "Agents", {"agents.instinct"}, {"agents.perception"}));
    // Cross-phase rules hold in both directions.
    module.tasks.push_back(
        Task(state, "game.score", "Completion", {"game.senses", "ecology.crops"}));
    ASSERT_EQ(session.RegisterModule("game.rules", std::move(module)), SessionModuleResult::Ok);

    auto expected = CoreTick();
    ASSERT_NO_FATAL_FAILURE(InsertBefore(expected, "agents.perception", {"Agents", "game.senses"}));
    // Ready ties resolve by id, so it runs before the core chain of its phase.
    ASSERT_NO_FATAL_FAILURE(InsertBefore(expected, "water.regional", {"Completion", "game.score"}));
    ASSERT_NO_FATAL_FAILURE(Tick(session, 2));
    EXPECT_EQ(session.GetSimulationScheduleTraceHash(), TraceHash(expected, 2));
    EXPECT_EQ(state.task_ticks, (std::vector<std::uint64_t>{1, 1, 2, 2}));

    ASSERT_EQ(session.UnregisterModule("game.rules"), SessionModuleResult::Ok);
    Luminumbra::ExecutionTrace after;
    for (int tick = 0; tick < 2; ++tick) {
        for (const auto& task : expected)
            after.record("phase", task.phase, task.id);
    }
    for (const auto& task : CoreTick())
        after.record("phase", task.phase, task.id);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(session.GetSimulationScheduleTraceHash(), after.hash());
    EXPECT_EQ(state.task_ticks.size(), 4u);
    EXPECT_EQ(session.UnregisterModule("game.rules"), SessionModuleResult::Ok);
}

TEST(SessionModules, NoRegistrationLeavesTheScheduleAndCropTraceUnchanged) {
    GameSession plain;
    GameSession visited;
    GameState state;
    SessionModule module = CommandModule(state);
    module.tasks.push_back(Task(state, "game.task", "Ecology"));
    ASSERT_EQ(visited.RegisterModule("game", std::move(module)), SessionModuleResult::Ok);
    ASSERT_EQ(visited.UnregisterModule("game"), SessionModuleResult::Ok);
    ASSERT_NO_FATAL_FAILURE(Tick(plain, 4));
    ASSERT_NO_FATAL_FAILURE(Tick(visited, 4));
    EXPECT_EQ(plain.GetSimulationScheduleTraceHash(), TraceHash(CoreTick(), 4));
    EXPECT_EQ(visited.GetSimulationScheduleTraceHash(), plain.GetSimulationScheduleTraceHash());
    EXPECT_EQ(visited.GetEcologyScheduleTraceHash(), plain.GetEcologyScheduleTraceHash());
    EXPECT_EQ(visited.GetCropScheduleTraceHash(), plain.GetCropScheduleTraceHash());
    EXPECT_TRUE(plain.TakeCommandResults().empty());
    EXPECT_TRUE(state.task_ticks.empty());
}

TEST(SessionModules, RefusedRegistrationsNameTheReasonAndChangeNothing) {
    GameSession session;
    GameState state;
    ASSERT_EQ(session.RegisterModule("owner", TaskModule(Task(state, "owner.task", "Agents"))),
              SessionModuleResult::Ok);
    const auto refuse = [&](SessionTask task) {
        return session.RegisterModule("other", TaskModule(std::move(task)));
    };
    EXPECT_EQ(session.RegisterModule("owner", TaskModule(Task(state, "owner.more", "Agents"))),
              SessionModuleResult::DuplicateModule);
    EXPECT_EQ(session.RegisterModule("owner", CommandModule(state)),
              SessionModuleResult::DuplicateModule);
    EXPECT_EQ(session.RegisterModule("other", {}), SessionModuleResult::InvalidModule);
    EXPECT_EQ(session.RegisterModule("", CommandModule(state)), SessionModuleResult::InvalidModule);
    EXPECT_EQ(session.RegisterModule("bad owner", CommandModule(state)),
              SessionModuleResult::InvalidModule);
    EXPECT_EQ(session.RegisterModule(std::string(Commands::Registry::MaxModuleName + 1, 'a'),
                                     CommandModule(state)),
              SessionModuleResult::InvalidModule);
    EXPECT_EQ(refuse(Task(state, "owner.task", "Agents")), SessionModuleResult::DuplicateTask);
    EXPECT_EQ(refuse(Task(state, "agents.scent", "Agents")), SessionModuleResult::DuplicateTask);
    EXPECT_EQ(refuse(Task(state, "bad id", "Agents")), SessionModuleResult::InvalidTask);
    auto empty = Task(state, "other.task", "Agents");
    empty.run = nullptr;
    EXPECT_EQ(refuse(empty), SessionModuleResult::InvalidTask);
    EXPECT_EQ(refuse(Task(state, "other.task", "Nowhere")), SessionModuleResult::UnknownPhase);
    // A real phase that does not run on every tick is refused as well.
    EXPECT_EQ(refuse(Task(state, "other.task", "HostPhysics")), SessionModuleResult::UnknownPhase);
    EXPECT_EQ(refuse(Task(state, "other.task", "Agents", {"missing"})),
              SessionModuleResult::MissingDependency);
    EXPECT_EQ(refuse(Task(state, "other.task", "Agents", {}, {"missing"})),
              SessionModuleResult::MissingDependency);
    EXPECT_EQ(refuse(Task(state, "other.task", "Agents", {"ecology.crops"})),
              SessionModuleResult::LaterPhaseDependency);
    EXPECT_EQ(refuse(Task(state, "other.task", "Ecology", {}, {"agents.scent"})),
              SessionModuleResult::LaterPhaseDependency);
    EXPECT_EQ(refuse(Task(state, "other.task", "Agents", {"agents.scent"}, {"agents.instinct"})),
              SessionModuleResult::Cycle);
    EXPECT_EQ(refuse(Task(state, "other.task", "Agents", {"other.task"})),
              SessionModuleResult::Cycle);
    SessionModule cycle;
    cycle.tasks.push_back(Task(state, "other.a", "Agents", {"other.b"}));
    cycle.tasks.push_back(Task(state, "other.b", "Agents", {"other.a"}));
    EXPECT_EQ(session.RegisterModule("other", std::move(cycle)), SessionModuleResult::Cycle);
    SessionModule large;
    for (std::size_t i = 0; i < Luminumbra::PhaseScheduler::MaxTasks; ++i)
        large.tasks.push_back(Task(state, "other." + std::to_string(i), "Agents"));
    EXPECT_EQ(session.RegisterModule("other", std::move(large)),
              SessionModuleResult::LimitExceeded);

    auto expected = CoreTick();
    ASSERT_NO_FATAL_FAILURE(InsertBefore(expected, "creatures.brain", {"Agents", "owner.task"}));
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(session.GetSimulationScheduleTraceHash(), TraceHash(expected, 1));
    EXPECT_EQ(state.task_ticks, (std::vector<std::uint64_t>{1}));
}

TEST(SessionModules, TasksAndCommandsRegisterTogetherOrNotAtAll) {
    GameSession session;
    GameState state;
    auto bad_graph = CommandModule(state);
    bad_graph.tasks.push_back(Task(state, "game.task", "Agents", {"missing"}));
    EXPECT_EQ(session.RegisterModule("game", std::move(bad_graph)),
              SessionModuleResult::MissingDependency);
    EXPECT_EQ(session.SubmitCommand("game.add 1", kAuthoritative).status,
              Commands::Status::UnknownCommand);

    auto bad_command = CommandModule(state);
    bad_command.commands.front().execute = nullptr;
    bad_command.tasks.push_back(Task(state, "game.task", "Agents"));
    EXPECT_EQ(session.RegisterModule("game", std::move(bad_command)),
              SessionModuleResult::InvalidCommand);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(session.GetSimulationScheduleTraceHash(), TraceHash(CoreTick(), 1));

    // Neither refusal reserved the owner, the task or the command.
    auto good = CommandModule(state);
    good.tasks.push_back(Task(state, "game.task", "Agents"));
    ASSERT_EQ(session.RegisterModule("game", std::move(good)), SessionModuleResult::Ok);
    // Another owner cannot take the name.
    EXPECT_EQ(session.RegisterModule("rival", CommandModule(state)),
              SessionModuleResult::InvalidCommand);
}

TEST(SessionModules, UnloadIsRefusedWhileAnotherModuleOrdersItselfAroundIt) {
    GameSession session;
    GameState first;
    GameState second;
    auto base = CommandModule(first);
    base.tasks.push_back(Task(first, "base.task", "Agents"));
    ASSERT_EQ(session.RegisterModule("base", std::move(base)), SessionModuleResult::Ok);
    ASSERT_EQ(session.RegisterModule(
                  "extension", TaskModule(Task(second, "extension.task", "Agents", {"base.task"}))),
              SessionModuleResult::Ok);
    EXPECT_EQ(session.UnregisterModule("base"), SessionModuleResult::MissingDependency);
    // The refused owner stays complete.
    ASSERT_EQ(session.SubmitCommand("game.add 1", kAuthoritative).status, Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(first.task_ticks.size(), 1u);
    EXPECT_EQ(second.task_ticks.size(), 1u);
    EXPECT_EQ(first.total, 1.0f);
    EXPECT_EQ(session.UnregisterModule("extension"), SessionModuleResult::Ok);
    EXPECT_EQ(session.UnregisterModule("base"), SessionModuleResult::Ok);
}

TEST(SessionModules, RegistrationDuringATickOrCommandIsBusy) {
    struct Reentrant {
        GameSession* session = nullptr;
        GameState extra;
        std::vector<SessionModuleResult> results;
        void Attempt() {
            results.push_back(session->RegisterModule("late", CommandModule(extra, "late.add")));
            results.push_back(session->UnregisterModule("game"));
        }
    } state;
    GameSession session;
    state.session = &session;
    SessionModule module;
    module.tasks.push_back({"game.task", "Agents", {}, {}, &state, [](void* opaque, const auto&) {
                                static_cast<Reentrant*>(opaque)->Attempt();
                            }});
    Commands::Definition command;
    command.name = "game.reenter";
    command.description = "Try to change modules from a command";
    command.authority = Commands::Authority::Authoritative;
    command.state = &state;
    command.execute = [](void* opaque, const Commands::Invocation&) {
        static_cast<Reentrant*>(opaque)->Attempt();
        return Commands::Result{};
    };
    // Availability also runs on admission, outside a tick.
    command.available = [](void* opaque) {
        static_cast<Reentrant*>(opaque)->Attempt();
        return Commands::Availability{};
    };
    module.commands.push_back(command);
    ASSERT_EQ(session.RegisterModule("game", std::move(module)), SessionModuleResult::Ok);
    ASSERT_EQ(session.SubmitCommand("game.reenter", kAuthoritative).status,
              Commands::Status::Queued);
    EXPECT_FALSE(state.results.empty());
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_GE(state.results.size(), 8u);
    EXPECT_TRUE(std::all_of(state.results.begin(), state.results.end(), [](auto result) {
        return result == SessionModuleResult::Busy;
    }));
    EXPECT_EQ(session.UnregisterModule("game"), SessionModuleResult::Ok);
}

struct Weights {
    int value = 5;
};

// One module with hooks: "rules" publishes a service and "scoring" uses it.
struct HookedModule {
    std::string name;
    std::vector<std::string>* log = nullptr;
    bool succeeds = true;
    Weights weights;
    GameSession* session = nullptr;
    SessionModuleResult nested = SessionModuleResult::Ok;
    int seen = 0;
};

bool StartHooked(void* state, GameSession& session, Luminumbra::ModuleRegistry& modules) noexcept {
    auto& self = *static_cast<HookedModule*>(state);
    self.log->push_back("start " + self.name);
    self.session = &session;
    self.nested = session.UnregisterModule("rules");
    if (self.name == "rules")
        return modules.publish("game.weights", self.weights) && self.succeeds;
    if (const auto* weights = modules.find_service<Weights>("game.weights"))
        self.seen = weights->value;
    return self.succeeds;
}

void StopHooked(void* state, GameSession& session) noexcept {
    auto& self = *static_cast<HookedModule*>(state);
    self.log->push_back("stop " + self.name);
    self.session = &session;
}

SessionModule Hooked(HookedModule& state) {
    SessionModule module;
    module.state = &state;
    module.start = StartHooked;
    module.stop = StopHooked;
    return module;
}

TEST(SessionModules, ServicesVersionsAndHooksFollowTheDeclaredDependencies) {
    std::vector<std::string> log;
    HookedModule rules{"rules", &log};
    HookedModule scoring{"scoring", &log};
    const auto scoring_module = [&](Luminumbra::ModuleVersion minimum) {
        auto module = Hooked(scoring);
        module.requires_services = {"game.weights"};
        module.requires_modules = {{"rules", minimum}};
        return module;
    };
    const auto rules_module = [&] {
        auto module = Hooked(rules);
        module.version = {1, 2, 0};
        module.provides = {"game.weights"};
        return module;
    };
    {
        GameSession session;
        EXPECT_EQ(session.RegisterModule("scoring", scoring_module({1, 0, 0})),
                  SessionModuleResult::MissingService);
        ASSERT_EQ(session.RegisterModule("rules", rules_module()), SessionModuleResult::Ok);
        EXPECT_EQ(rules.nested, SessionModuleResult::Busy) << "a hook cannot change the modules";
        EXPECT_EQ(session.RegisterModule("copy", rules_module()),
                  SessionModuleResult::DuplicateService);
        EXPECT_EQ(session.RegisterModule("scoring", scoring_module({1, 3, 0})),
                  SessionModuleResult::IncompatibleVersion);
        EXPECT_EQ(session.RegisterModule("scoring", scoring_module({2, 0, 0})),
                  SessionModuleResult::IncompatibleVersion);
        EXPECT_EQ(log, (std::vector<std::string>{"start rules"}));

        ASSERT_EQ(session.RegisterModule("scoring", scoring_module({1, 2, 0})),
                  SessionModuleResult::Ok);
        EXPECT_EQ(scoring.seen, 5);
        EXPECT_EQ(session.UnregisterModule("rules"), SessionModuleResult::MissingDependency);
        ASSERT_NO_FATAL_FAILURE(Tick(session));
        // The core schedule does not see modules without tasks.
        EXPECT_EQ(session.GetSimulationScheduleTraceHash(), TraceHash(CoreTick(), 1));
    }
    EXPECT_EQ(log,
              (std::vector<std::string>{
                  "start rules", "start scoring", "stop scoring", "stop rules"}))
        << "destroying the session stops each module once, users first";
}

TEST(SessionModules, AFailedStartLeavesNoTaskCommandOrServiceBehind) {
    GameSession session;
    std::vector<std::string> log;
    HookedModule rules{"rules", &log, false};
    GameState state;
    const auto module = [&] {
        auto made = Hooked(rules);
        made.provides = {"game.weights"};
        made.tasks.push_back(Task(state, "game.task", "Agents"));
        made.commands.push_back(AddCommand(state));
        return made;
    };
    EXPECT_EQ(session.RegisterModule("rules", module()), SessionModuleResult::StartFailed);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_TRUE(state.task_ticks.empty());
    EXPECT_EQ(session.GetSimulationScheduleTraceHash(), TraceHash(CoreTick(), 1));
    EXPECT_NE(session.SubmitCommand("game.add 1", kAuthoritative).status,
              Commands::Status::Queued);

    rules.succeeds = true;
    ASSERT_EQ(session.RegisterModule("rules", module()), SessionModuleResult::Ok);
    ASSERT_EQ(session.UnregisterModule("rules"), SessionModuleResult::Ok);
    EXPECT_EQ(log, (std::vector<std::string>{"start rules", "start rules", "stop rules"}));
}

struct Draws {
    std::vector<std::uint64_t> values;
};

void DrawTask(void* state, const SessionTaskContext& context) {
    auto& draws = *static_cast<Draws*>(state);
    draws.values.push_back(context.Random("spawn").next_u64());
    draws.values.push_back(context.Random("spawn", 9).next_u64());
}

TEST(SessionModules, RandomStreamsDependOnTheModuleAndTickOnly) {
    const auto module = [](Draws& draws, const std::string& task) {
        SessionModule made;
        made.tasks.push_back({task, "Agents", {}, {}, &draws, DrawTask});
        return made;
    };
    Draws alone;
    Draws beside;
    Draws other;
    {
        GameSession session;
        ASSERT_EQ(session.RegisterModule("game", module(alone, "game.draw")),
                  SessionModuleResult::Ok);
        ASSERT_NO_FATAL_FAILURE(Tick(session, 2));
    }
    {
        GameSession session;
        // Another module draws first in every tick.
        ASSERT_EQ(session.RegisterModule("other", module(other, "a.draw")),
                  SessionModuleResult::Ok);
        ASSERT_EQ(session.RegisterModule("game", module(beside, "game.draw")),
                  SessionModuleResult::Ok);
        ASSERT_NO_FATAL_FAILURE(Tick(session, 2));
    }
    ASSERT_EQ(alone.values.size(), 4u);
    EXPECT_EQ(alone.values, beside.values);
    EXPECT_NE(alone.values, other.values);
    auto distinct = alone.values;
    std::ranges::sort(distinct);
    EXPECT_EQ(std::ranges::unique(distinct).begin(), distinct.end());
}

TEST(SessionCommands, ApplyAtTheNextTickBeforeModuleTasksInAdmissionOrder) {
    GameSession session;
    GameState state;
    auto module = CommandModule(state);
    module.tasks.push_back(
        {"game.first", "Activation", {}, {"regions.sync"}, &state, [](void* opaque, const auto&) {
             auto& target = *static_cast<GameState*>(opaque);
             // The command already ran when the first task of the tick starts.
             EXPECT_EQ(target.applied.size(), target.task_ticks.empty() ? 2u : 3u);
             target.task_ticks.push_back(0);
         }});
    ASSERT_EQ(session.RegisterModule("game", std::move(module)), SessionModuleResult::Ok);
    const auto queued = session.SubmitCommand("game.add 2", kAuthoritative);
    EXPECT_EQ(queued.status, Commands::Status::Queued);
    EXPECT_EQ(queued.tick, 1u);
    EXPECT_EQ(session.SubmitCommand("game.add 3", kAuthoritative).status, Commands::Status::Queued);
    EXPECT_TRUE(state.applied.empty());
    EXPECT_TRUE(session.TakeCommandResults().empty());
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(session.SubmitCommand("game.add 4", kAuthoritative).tick, 2u);
    // Two ticks in one host frame: the queue drains at the first of them.
    ASSERT_EQ(session.TickSimulation(2 * session.GetSimulationClock().fixed_dt()), 2u);
    EXPECT_EQ(state.applied,
              (std::vector<std::pair<std::uint64_t, float>>{{1, 2.0f}, {1, 3.0f}, {2, 4.0f}}));
    const auto results = session.TakeCommandResults();
    ASSERT_EQ(results.size(), 3u);
    EXPECT_EQ(results[0].arguments, (std::vector<std::string>{"2"}));
    EXPECT_EQ(results[2].result.tick, 2u);
    EXPECT_EQ(results[2].result.status, Commands::Status::Ok);
    EXPECT_TRUE(session.TakeCommandResults().empty());
}

TEST(SessionCommands, UnauthorisedOrInvalidCommandsHaveNoEffect) {
    GameSession session;
    GameState state;
    ASSERT_EQ(session.RegisterModule("game", CommandModule(state)), SessionModuleResult::Ok);
    const auto status = [&](const char* line, Commands::Context context) {
        const auto result = session.SubmitCommand(line, context);
        EXPECT_FALSE(result.message.empty()) << line;
        return result.status;
    };
    EXPECT_EQ(status("game.add 1", {Commands::EntryPoint::Console, Commands::Authority::Local}),
              Commands::Status::Denied);
    EXPECT_EQ(status("game.add 1",
                     {Commands::EntryPoint::Headless,
                      Commands::Authority::Authoritative,
                      Commands::Permission::ReadOnly}),
              Commands::Status::Denied);
    EXPECT_EQ(status("game.add 99", kAuthoritative), Commands::Status::InvalidInput);
    EXPECT_EQ(status("game.add", kAuthoritative), Commands::Status::InvalidInput);
    EXPECT_EQ(status("game.other 1", kAuthoritative), Commands::Status::UnknownCommand);
    EXPECT_EQ(session.GetSimulationCommands().PendingCount(), 0u);
    ASSERT_NO_FATAL_FAILURE(Tick(session, 2));
    EXPECT_TRUE(state.applied.empty());
    EXPECT_TRUE(session.TakeCommandResults().empty());
}

TEST(SessionCommands, UnloadCancelsQueuedWorkAndReloadDoesNotReviveIt) {
    GameSession session;
    GameState kept;
    GameState reloaded;
    ASSERT_EQ(session.RegisterModule("kept", CommandModule(kept, "kept.add")),
              SessionModuleResult::Ok);
    {
        GameState unloaded;
        ASSERT_EQ(session.RegisterModule("game", CommandModule(unloaded)), SessionModuleResult::Ok);
        ASSERT_EQ(session.SubmitCommand("game.add 5", kAuthoritative).status,
                  Commands::Status::Queued);
        ASSERT_EQ(session.SubmitCommand("kept.add 6", kAuthoritative).status,
                  Commands::Status::Queued);
        ASSERT_EQ(session.UnregisterModule("game"), SessionModuleResult::Ok);
    }
    // The old state is gone. Running the queued entry would touch freed memory.
    EXPECT_EQ(session.SubmitCommand("game.add 1", kAuthoritative).status,
              Commands::Status::UnknownCommand);
    ASSERT_EQ(session.RegisterModule("game", CommandModule(reloaded)), SessionModuleResult::Ok);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_TRUE(reloaded.applied.empty());
    EXPECT_EQ(kept.total, 6.0f);
    const auto results = session.TakeCommandResults();
    ASSERT_EQ(results.size(), 2u);
    EXPECT_EQ(results[0].name, "game.add");
    EXPECT_EQ(results[0].result.status, Commands::Status::Unavailable);
    EXPECT_FALSE(results[0].result.message.empty());
    EXPECT_EQ(results[1].name, "kept.add");
    EXPECT_EQ(results[1].result.status, Commands::Status::Ok);
}

TEST(SessionCommands, ReplayingTheSameSubmissionsGivesEqualResultsAndHashes) {
    struct Outcome {
        std::vector<std::string> results;
        std::vector<std::pair<std::uint64_t, float>> applied;
        std::uint64_t schedule = 0;
    };
    const auto run = [](Commands::EntryPoint entry) {
        GameSession session;
        GameState state;
        Outcome outcome;
        auto module = CommandModule(state);
        module.tasks.push_back(Task(state, "game.task", "Completion"));
        EXPECT_EQ(session.RegisterModule("game", std::move(module)), SessionModuleResult::Ok);
        const Commands::Context context{entry, Commands::Authority::Authoritative};
        for (int tick = 0; tick < 6; ++tick) {
            if (tick % 2 == 0)
                session.SubmitCommand("game.add " + std::to_string(tick), context);
            if (tick == 4)
                session.SubmitCommand("game.add 1.5", context);
            EXPECT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            for (const auto& entry_result : session.TakeCommandResults())
                outcome.results.push_back(entry_result.name + '@' +
                                          std::to_string(entry_result.result.tick) + ' ' +
                                          entry_result.result.message);
        }
        outcome.applied = state.applied;
        outcome.schedule = session.GetSimulationScheduleTraceHash();
        return outcome;
    };
    const auto console = run(Commands::EntryPoint::Console);
    const auto headless = run(Commands::EntryPoint::Headless);
    EXPECT_EQ(console.results.size(), 4u);
    EXPECT_EQ(console.results, headless.results);
    EXPECT_EQ(console.applied, headless.applied);
    EXPECT_EQ(console.schedule, headless.schedule);
}

TEST(SessionCommands, AFaultedTickReturnsQueuedWorkAndRefusesMore) {
    GameSession session;
    session.SetActiveRegionsEnabled(true);
    GameState state;
    ASSERT_EQ(session.RegisterModule("game", CommandModule(state)), SessionModuleResult::Ok);
    auto& bus = session.GetSimulationEventBus();
    Commands::Status during = Commands::Status::Failed;
    bus.subscribe([&](const luminumbra::simulation::SimulationEvent&) {
        // The current tick has consumed its queue, so this targets the next one.
        during = session.SubmitCommand("game.add 1", kAuthoritative).status;
        throw std::runtime_error("Delivery failed");
    });
    bus.publish(1, "command", "first");
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_TRUE(session.GetRegionSchedulerFault().has_value());
    EXPECT_EQ(during, Commands::Status::Queued);
    // The next host frame advances nothing and hands the queue back.
    EXPECT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 0u);
    const auto results = session.TakeCommandResults();
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].result.status, Commands::Status::Unavailable);
    EXPECT_TRUE(state.applied.empty());
    EXPECT_EQ(session.SubmitCommand("game.add 1", kAuthoritative).status,
              Commands::Status::Unavailable);
    // Unload still works after a fault.
    EXPECT_EQ(session.UnregisterModule("game"), SessionModuleResult::Ok);
}
} // namespace
