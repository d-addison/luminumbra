#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/core/ModuleRegistry.h"
#include "luminumbra_common/core/OrderedEventBus.h"
#include "luminumbra_common/core/PhaseScheduler.h"
#include "luminumbra_common/core/SimulationClock.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {

using Luminumbra::ModuleDescriptor;
using Luminumbra::ModuleRegistry;
using Luminumbra::ModuleResult;
using Luminumbra::PhaseScheduler;
using Luminumbra::PhaseTask;
using Luminumbra::ScheduleResult;

// Fixed hook log: no allocation or throwing assertions inside noexcept hooks.
struct HookLog {
    std::array<int, 32> entries{};
    std::size_t count = 0;
    void append(int entry) noexcept {
        if (count < entries.size()) {
            entries[count] = entry;
        }
        ++count;
    }
    std::vector<int> values() const {
        return {entries.begin(),
                entries.begin() + static_cast<std::ptrdiff_t>(std::min(count, entries.size()))};
    }
};

struct HookContext {
    HookLog* log = nullptr;
    int id = 0;
    bool succeeds = true;
};

bool StartHook(void* data) noexcept {
    auto& context = *static_cast<HookContext*>(data);
    context.log->append(context.id);
    return context.succeeds;
}

void StopHook(void* data) noexcept {
    auto& context = *static_cast<HookContext*>(data);
    context.log->append(-context.id);
}

ModuleDescriptor Module(std::string_view id,
                        const std::vector<std::string>& provides = {},
                        const std::vector<std::string>& required = {},
                        HookContext* context = nullptr) {
    return {std::string(id), provides, required, StartHook, StopHook, context};
}

std::vector<std::string> RunPhase(PhaseScheduler& scheduler, std::size_t index) {
    std::vector<std::string> executed;
    EXPECT_EQ(scheduler.execute(index, [&](std::string_view id) { executed.emplace_back(id); }),
              ScheduleResult::Ok);
    return executed;
}

TEST(ModuleLifecycleTest, TopologicalStartupReverseShutdownAndIdempotence) {
    HookLog log;
    std::array<HookContext, 4> contexts{
        {{&log, 1, true}, {&log, 2, true}, {&log, 3, true}, {&log, 4, true}}};
    ModuleRegistry registry;
    ASSERT_EQ(registry.register_module(Module("a", {}, {"world"}, &contexts[0])), ModuleResult::Ok);
    ASSERT_EQ(registry.register_module(Module("z", {"world"}, {}, &contexts[1])), ModuleResult::Ok);
    ASSERT_EQ(registry.register_module(Module("b", {}, {}, &contexts[2])), ModuleResult::Ok);
    ASSERT_EQ(registry.register_module(Module("c", {}, {"world", "world"}, &contexts[3])),
              ModuleResult::Ok);
    ASSERT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_TRUE(registry.running());
    EXPECT_EQ(log.values(), (std::vector<int>{3, 2, 1, 4}));
    EXPECT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_EQ(log.count, 4U);
    EXPECT_EQ(registry.register_module(Module("extra")), ModuleResult::Busy);
    EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_FALSE(registry.running());
    EXPECT_EQ(log.values(), (std::vector<int>{3, 2, 1, 4, -4, -1, -2, -3}));
    const auto stopped_hash = registry.execution_trace_hash();
    EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_EQ(registry.execution_trace_hash(), stopped_hash);
    ASSERT_EQ(registry.startup(), ModuleResult::Ok);
    ASSERT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_EQ(log.count, 16U);
}

TEST(ModuleLifecycleTest, DestructorStopsLiveModulesExactlyOnce) {
    HookLog log;
    HookContext context{&log, 1, true};
    {
        ModuleRegistry registry;
        ASSERT_EQ(registry.register_module(Module("owned", {}, {}, &context)), ModuleResult::Ok);
        ASSERT_EQ(registry.startup(), ModuleResult::Ok);
    }
    EXPECT_EQ(log.values(), (std::vector<int>{1, -1}));
    EXPECT_FALSE(std::is_copy_constructible_v<ModuleRegistry>);
    EXPECT_FALSE(std::is_move_constructible_v<ModuleRegistry>);
}

TEST(ModuleLifecycleTest, FailedStartupUnwindsOnlySuccessfulHooksAndCanRetry) {
    for (std::size_t failed = 0; failed < 3; ++failed) {
        HookLog log;
        std::array<HookContext, 3> contexts{{{&log, 1, true}, {&log, 2, true}, {&log, 3, true}}};
        contexts[failed].succeeds = false;
        ModuleRegistry registry;
        ASSERT_EQ(registry.register_module(Module("a", {"a"}, {}, &contexts[0])), ModuleResult::Ok);
        ASSERT_EQ(registry.register_module(Module("b", {"b"}, {"a"}, &contexts[1])),
                  ModuleResult::Ok);
        ASSERT_EQ(registry.register_module(Module("c", {}, {"b"}, &contexts[2])), ModuleResult::Ok);
        EXPECT_EQ(registry.startup(), ModuleResult::StartupFailed);
        EXPECT_FALSE(registry.running());
        std::vector<int> expected;
        for (std::size_t index = 0; index <= failed; ++index) {
            expected.push_back(static_cast<int>(index + 1));
        }
        for (std::size_t index = failed; index > 0; --index) {
            expected.push_back(-static_cast<int>(index));
        }
        EXPECT_EQ(log.values(), expected);
        const auto hash = registry.execution_trace_hash();
        EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
        EXPECT_EQ(registry.execution_trace_hash(), hash);
        contexts[failed].succeeds = true;
        ASSERT_EQ(registry.startup(), ModuleResult::Ok);
        ASSERT_EQ(registry.shutdown(), ModuleResult::Ok);
        EXPECT_EQ(log.count, expected.size() + 6);
    }
}

TEST(ModuleLifecycleTest, MissingServiceRefusesBeforeHooksAndAllowsRepair) {
    HookLog log;
    HookContext context{&log, 1, true};
    ModuleRegistry registry;
    ASSERT_EQ(registry.register_module(Module("consumer", {}, {"service"}, &context)),
              ModuleResult::Ok);
    const auto hash = registry.execution_trace_hash();
    EXPECT_EQ(registry.startup(), ModuleResult::MissingService);
    EXPECT_EQ(registry.execution_trace_hash(), hash);
    EXPECT_EQ(log.count, 0U);
    ASSERT_EQ(registry.register_module({"provider", {"service"}, {}, nullptr, nullptr, nullptr}),
              ModuleResult::Ok);
    EXPECT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_EQ(log.values(), (std::vector<int>{1, -1}));
}

TEST(ModuleLifecycleTest, SelfAndMultiModuleCyclesRefuseBeforeAnyHooks) {
    for (const bool self_dependency : {false, true}) {
        HookLog log;
        HookContext context{&log, 1, true};
        ModuleRegistry registry;
        ASSERT_EQ(
            registry.register_module(Module("a", {"a"}, {self_dependency ? "a" : "b"}, &context)),
            ModuleResult::Ok);
        ASSERT_EQ(registry.register_module(Module("b", {"b"}, {"a"}, &context)), ModuleResult::Ok);
        ASSERT_EQ(registry.register_module(Module("independent", {}, {}, &context)),
                  ModuleResult::Ok);
        const auto hash = registry.execution_trace_hash();
        EXPECT_EQ(registry.startup(), ModuleResult::Cycle);
        EXPECT_EQ(registry.execution_trace_hash(), hash);
        EXPECT_EQ(log.count, 0U);
        EXPECT_FALSE(registry.running());
    }
}

TEST(ModuleLifecycleTest, DuplicateIdsAndAmbiguousProvidersLeaveRegistrationUnchanged) {
    ModuleRegistry registry;
    ASSERT_EQ(registry.register_module({"a", {"one"}, {}, nullptr, nullptr, nullptr}),
              ModuleResult::Ok);
    EXPECT_EQ(registry.register_module(Module("a")), ModuleResult::DuplicateId);
    EXPECT_EQ(registry.register_module(Module("b", {"one"})), ModuleResult::DuplicateService);
    EXPECT_EQ(registry.register_module(Module("b", {"two", "two"})),
              ModuleResult::DuplicateService);
    EXPECT_EQ(registry.size(), 1U);
    EXPECT_EQ(registry.register_module({"b", {"two"}, {}, nullptr, nullptr, nullptr}),
              ModuleResult::Ok);
    EXPECT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
}

TEST(ModuleLifecycleTest, OptionalHooksAndEmptyRegistryAreValid) {
    HookLog log;
    HookContext context{&log, 1, true};
    ModuleRegistry registry;
    const auto empty_hash = registry.execution_trace_hash();
    EXPECT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_EQ(registry.execution_trace_hash(), empty_hash);
    ASSERT_EQ(registry.register_module({"no_hooks", {}, {}, nullptr, nullptr, nullptr}),
              ModuleResult::Ok);
    ASSERT_EQ(registry.register_module({"only_start", {}, {}, StartHook, nullptr, &context}),
              ModuleResult::Ok);
    ASSERT_EQ(registry.register_module({"only_stop", {}, {}, nullptr, StopHook, &context}),
              ModuleResult::Ok);
    EXPECT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_EQ(log.values(), (std::vector<int>{1, -1}));
}

struct ReentryContext {
    ModuleRegistry* registry = nullptr;
    std::array<ModuleResult, 6> results{};
};

bool ReentrantStart(void* data) noexcept {
    auto& context = *static_cast<ReentryContext*>(data);
    context.results[0] = context.registry->startup();
    context.results[1] = context.registry->shutdown();
    context.results[2] = context.registry->register_module({});
    return true;
}

void ReentrantStop(void* data) noexcept {
    auto& context = *static_cast<ReentryContext*>(data);
    context.results[3] = context.registry->startup();
    context.results[4] = context.registry->shutdown();
    context.results[5] = context.registry->register_module({});
}

TEST(ModuleLifecycleTest, LifecycleHooksCannotReenterOrMutateTheirRegistry) {
    ReentryContext context;
    ModuleRegistry registry;
    context.registry = &registry;
    ASSERT_EQ(
        registry.register_module({"guarded", {}, {}, ReentrantStart, ReentrantStop, &context}),
        ModuleResult::Ok);
    ASSERT_EQ(registry.startup(), ModuleResult::Ok);
    ASSERT_EQ(registry.shutdown(), ModuleResult::Ok);
    for (const auto result : context.results) {
        EXPECT_EQ(result, ModuleResult::Busy);
    }
}

TEST(ModuleLifecycleTest, LifecycleTraceIsIdenticalForEveryRegistrationPermutation) {
    std::array<std::size_t, 3> permutation{0, 1, 2};
    std::uint64_t expected_hash = 0;
    do {
        HookLog log;
        std::array<HookContext, 3> contexts{{{&log, 1, true}, {&log, 2, true}, {&log, 3, true}}};
        const std::array<ModuleDescriptor, 3> modules{Module("z", {"service"}, {}, &contexts[0]),
                                                      Module("a", {}, {"service"}, &contexts[1]),
                                                      Module("b", {}, {}, &contexts[2])};
        ModuleRegistry registry;
        for (const auto index : permutation) {
            ASSERT_EQ(registry.register_module(modules[index]), ModuleResult::Ok);
        }
        ASSERT_EQ(registry.startup(), ModuleResult::Ok);
        ASSERT_EQ(registry.shutdown(), ModuleResult::Ok);
        EXPECT_EQ(log.values(), (std::vector<int>{3, 1, 2, -2, -1, -3}));
        if (expected_hash == 0) {
            expected_hash = registry.execution_trace_hash();
        }
        EXPECT_EQ(registry.execution_trace_hash(), expected_hash);
    } while (std::next_permutation(permutation.begin(), permutation.end()));
}

struct ModuleCommandHost {
    HookLog hooks;
    luminumbra::core::OrderedEventBus bus;
    std::vector<std::string> received;

    static bool Subscribe(void* data) noexcept {
        auto& host = *static_cast<ModuleCommandHost*>(data);
        try {
            host.bus.subscribe([&host](const auto& command) {
                host.received.push_back(command.topic + "=" + command.payload);
            });
        } catch (...) {
            return false;
        }
        host.hooks.append(2);
        return true;
    }

    static void Disconnect(void* data) noexcept {
        auto& host = *static_cast<ModuleCommandHost*>(data);
        host.bus.clear();
        host.hooks.append(-2);
    }
};

TEST(ModuleLifecycleTest, GameFreeHostOrdersCommandsAndReleasesSubscriptionsOnRollbackAndExit) {
    using luminumbra::core::DeterministicRng;
    std::array<std::size_t, 3> order{0, 1, 2};
    do {
        ModuleCommandHost host;
        HookContext clock_hook{&host.hooks, 1, true};
        HookContext consumer{&host.hooks, 3, false};
        const std::array<ModuleDescriptor, 3> modules{
            Module("time", {"clock.v1"}, {}, &clock_hook),
            ModuleDescriptor{"queue",
                             {"commands.v1"},
                             {"clock.v1"},
                             ModuleCommandHost::Subscribe,
                             ModuleCommandHost::Disconnect,
                             &host},
            Module("apply", {}, {"commands.v1"}, &consumer)};
        const std::array<PhaseTask, 3> tasks{{
            {"west", "Input", {}},
            {"east", "Input", {}},
            {"apply", "Commit", {"east", "west"}},
        }};
        {
            ModuleRegistry registry;
            PhaseScheduler scheduler;
            std::vector<PhaseTask> declarations;
            for (const auto index : order) {
                ASSERT_EQ(registry.register_module(modules[index]), ModuleResult::Ok);
                declarations.push_back(tasks[index]);
            }
            ASSERT_EQ(scheduler.compile({"Input", "Commit"}, declarations), ScheduleResult::Ok);
            ASSERT_EQ(registry.startup(), ModuleResult::StartupFailed);
            EXPECT_EQ(host.hooks.values(), (std::vector<int>{1, 2, 3, -2, -1}));
            host.bus.publish(0, "rollback", "");
            host.bus.drain_without_capture(0);
            EXPECT_TRUE(host.received.empty());

            consumer.succeeds = true;
            ASSERT_EQ(registry.startup(), ModuleResult::Ok);
            ASSERT_EQ(registry.startup(), ModuleResult::Ok);
            luminumbra::core::SimulationClock clock;
            Luminumbra::ExecutionTrace expected;
            std::vector<std::string> commands;
            for (std::uint64_t tick = 1; tick <= 2; ++tick) {
                ASSERT_EQ(clock.advance(clock.fixed_dt()), 1u);
                const auto submit = [&](std::string_view id) {
                    auto rng = DeterministicRng::for_module(42, id, "move", 7, clock.tick_count());
                    static_cast<void>(host.bus.schedule_at(
                        clock.tick_count(), std::string(id), std::to_string(rng.next_u64())));
                };
                ASSERT_EQ(scheduler.execute(0, submit), ScheduleResult::Ok);
                host.bus.drain_without_capture(tick - 1);
                EXPECT_EQ(host.bus.pending_count(), 2u);
                EXPECT_EQ(host.received, commands);
                ASSERT_EQ(scheduler.execute(1,
                                            [&](std::string_view id) {
                                                if (id == "apply")
                                                    host.bus.drain_without_capture(
                                                        clock.tick_count());
                                            }),
                          ScheduleResult::Ok);
                for (const auto* id : {"east", "west"}) {
                    expected.record("phase", "Input", id);
                    auto rng = DeterministicRng::for_module(42, id, "move", 7, tick);
                    commands.push_back(std::string(id) + "=" + std::to_string(rng.next_u64()));
                }
                expected.record("phase", "Commit", "apply");
                EXPECT_EQ(host.received, commands);
                EXPECT_EQ(scheduler.execution_trace_hash(), expected.hash());
            }
            host.bus.publish(3, "pending", "");
            // Exercise both explicit shutdown and scope exit with live modules.
            if (order.front() == 0) {
                EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
                EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
            }
        }
        EXPECT_EQ(host.hooks.values(), (std::vector<int>{1, 2, 3, -2, -1, 1, 2, 3, -3, -2, -1}));
        EXPECT_EQ(host.bus.pending_count(), 0u);
        host.bus.publish(4, "stopped", "");
        host.bus.drain_without_capture(4);
        EXPECT_EQ(host.received.size(), 4u);
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST(ModuleLifecycleTest, NamedPhasesUseDependencyOrderAndIdTiesAcrossEveryPermutation) {
    const std::array<PhaseTask, 4> tasks{{{"z", "PrePhysics", {}},
                                          {"a", "PrePhysics", {"z"}},
                                          {"b", "PrePhysics", {}},
                                          {"tick", "PostTick", {"a"}}}};
    std::array<std::size_t, 4> permutation{0, 1, 2, 3};
    std::uint64_t expected_hash = 0;
    do {
        PhaseScheduler scheduler;
        std::vector<PhaseTask> shuffled;
        for (const auto index : permutation) {
            shuffled.push_back(tasks[index]);
        }
        ASSERT_EQ(scheduler.compile({"PrePhysics", "Physics", "PostTick"}, shuffled),
                  ScheduleResult::Ok);
        EXPECT_EQ(RunPhase(scheduler, 0), (std::vector<std::string>{"b", "z", "a"}));
        EXPECT_TRUE(RunPhase(scheduler, 1).empty());
        EXPECT_EQ(RunPhase(scheduler, 2), (std::vector<std::string>{"tick"}));
        if (expected_hash == 0) {
            expected_hash = scheduler.execution_trace_hash();
        }
        EXPECT_EQ(scheduler.execution_trace_hash(), expected_hash);
    } while (std::next_permutation(permutation.begin(), permutation.end()));
}

TEST(ModuleLifecycleTest, NewlyReadyLowerIdPrecedesAnAlreadyReadyHigherId) {
    PhaseScheduler scheduler;
    ASSERT_EQ(scheduler.compile({"PrePhysics", "PostTick"},
                                {{"z", "PrePhysics", {}},
                                 {"a", "PrePhysics", {"z", "z"}},
                                 {"b", "PrePhysics", {"z"}},
                                 {"tick", "PostTick", {"b"}}}),
              ScheduleResult::Ok);
    EXPECT_EQ(RunPhase(scheduler, 0), (std::vector<std::string>{"z", "a", "b"}));
    EXPECT_EQ(RunPhase(scheduler, 1), (std::vector<std::string>{"tick"}));
    EXPECT_EQ(scheduler.execution_trace_hash(), 0x2405b2651614b029ULL);
}

TEST(ModuleLifecycleTest, InvalidGraphsPreserveThePreviouslyCompiledScheduleAndTrace) {
    struct InvalidGraph {
        std::vector<std::string> phases;
        std::vector<PhaseTask> tasks;
        ScheduleResult result;
    };
    const std::vector<InvalidGraph> cases{
        {{"P", "P"}, {}, ScheduleResult::DuplicateId},
        {{"P"}, {{"a", "P", {}}, {"a", "P", {}}}, ScheduleResult::DuplicateId},
        {{"P"}, {{"a", "Q", {}}}, ScheduleResult::UnknownPhase},
        {{"P"}, {{"a", "P", {"missing"}}}, ScheduleResult::MissingDependency},
        {{"P", "Q"}, {{"a", "P", {"b"}}, {"b", "Q", {}}}, ScheduleResult::LaterPhaseDependency},
        {{"P"}, {{"a", "P", {"a"}}}, ScheduleResult::Cycle},
        {{"P"}, {{"a", "P", {"b"}}, {"b", "P", {"a"}}}, ScheduleResult::Cycle},
        {{""}, {}, ScheduleResult::InvalidIdentifier},
        {{"P"}, {{"", "P", {}}}, ScheduleResult::InvalidIdentifier},
        {{"P"}, {{"a", "", {}}}, ScheduleResult::InvalidIdentifier},
        {{"P"}, {{"a", "P", {""}}}, ScheduleResult::InvalidIdentifier},
        {{"P"}, {{"a", "P", {std::string(129, 'a')}}}, ScheduleResult::InvalidIdentifier},
        {{"P"}, {{"has space", "P", {}}}, ScheduleResult::InvalidIdentifier},
        {{std::string(129, 'a')}, {}, ScheduleResult::InvalidIdentifier},
        {{"P"}, {{"a", std::string(129, 'a'), {}}}, ScheduleResult::InvalidIdentifier},
    };
    for (const auto& entry : cases) {
        PhaseScheduler scheduler;
        ASSERT_EQ(scheduler.compile({"P"}, {{"original", "P", {}}}), ScheduleResult::Ok);
        const auto hash = scheduler.execution_trace_hash();
        EXPECT_EQ(scheduler.compile(entry.phases, entry.tasks), entry.result);
        EXPECT_EQ(scheduler.execution_trace_hash(), hash);
        EXPECT_EQ(RunPhase(scheduler, 0), (std::vector<std::string>{"original"}));
    }
}

TEST(ModuleLifecycleTest, ExecuteRejectsUnknownPhaseAndReentryAndCompileDuringExecution) {
    PhaseScheduler scheduler;
    std::size_t visits = 0;
    EXPECT_EQ(scheduler.execute(0, [&](std::string_view) { ++visits; }),
              ScheduleResult::UnknownPhase);
    ASSERT_EQ(scheduler.compile({"P"}, {{"a", "P", {}}}), ScheduleResult::Ok);
    const auto hash = scheduler.execution_trace_hash();
    EXPECT_EQ(scheduler.execute(1, [&](std::string_view) { ++visits; }),
              ScheduleResult::UnknownPhase);
    EXPECT_EQ(scheduler.execution_trace_hash(), hash);
    EXPECT_EQ(scheduler.execute(0,
                                [&](std::string_view) {
                                    ++visits;
                                    EXPECT_EQ(
                                        scheduler.execute(0, [&](std::string_view) { ++visits; }),
                                        ScheduleResult::Busy);
                                    EXPECT_EQ(scheduler.compile({}, {}), ScheduleResult::Busy);
                                }),
              ScheduleResult::Ok);
    EXPECT_EQ(visits, 1U);
    EXPECT_EQ(RunPhase(scheduler, 0), (std::vector<std::string>{"a"}));
}

TEST(ModuleLifecycleTest, ThrowingVisitorReleasesExecutionGuard) {
    PhaseScheduler scheduler;
    ASSERT_EQ(scheduler.compile({"P"}, {{"a", "P", {}}}), ScheduleResult::Ok);
    EXPECT_THROW(scheduler.execute(0, [](std::string_view) { throw std::runtime_error("stop"); }),
                 std::runtime_error);
    EXPECT_EQ(RunPhase(scheduler, 0), (std::vector<std::string>{"a"}));
    EXPECT_EQ(scheduler.compile({}, {}), ScheduleResult::Ok);
}

TEST(ModuleLifecycleTest, EmptyPhasesAreValidAndVisitsAreLimitedToSelectedParticipants) {
    PhaseScheduler scheduler;
    EXPECT_EQ(scheduler.compile({}, {}), ScheduleResult::Ok);
    std::vector<PhaseTask> tasks;
    for (std::size_t index = 0; index < PhaseScheduler::MaxTasks - 1; ++index) {
        tasks.push_back({"other" + std::to_string(index), "Other", {}});
    }
    tasks.push_back({"selected", "Selected", {}});
    ASSERT_EQ(scheduler.compile({"Other", "Empty", "Selected"}, tasks), ScheduleResult::Ok);
    const auto hash = scheduler.execution_trace_hash();
    EXPECT_TRUE(RunPhase(scheduler, 1).empty());
    EXPECT_EQ(scheduler.execution_trace_hash(), hash);
    EXPECT_EQ(RunPhase(scheduler, 2), (std::vector<std::string>{"selected"}));
    EXPECT_EQ(RunPhase(scheduler, 0).size(), PhaseScheduler::MaxTasks - 1);
}

TEST(ModuleLifecycleTest, TraceSeparatesEventPhaseIdAndExecutionOrder) {
    Luminumbra::ExecutionTrace first;
    Luminumbra::ExecutionTrace second;
    first.record("ab", "c", "d");
    second.record("a", "bc", "d");
    EXPECT_NE(first.hash(), second.hash());
    Luminumbra::ExecutionTrace third;
    third.record("ab", "d", "c");
    EXPECT_NE(first.hash(), third.hash());
    PhaseScheduler scheduler;
    ASSERT_EQ(scheduler.compile({"P"}, {{"a", "P", {}}, {"b", "P", {}}}), ScheduleResult::Ok);
    RunPhase(scheduler, 0);
    const auto original_hash = scheduler.execution_trace_hash();
    PhaseScheduler reordered;
    ASSERT_EQ(reordered.compile({"P"}, {{"a", "P", {"b"}}, {"b", "P", {}}}), ScheduleResult::Ok);
    RunPhase(reordered, 0);
    EXPECT_NE(reordered.execution_trace_hash(), original_hash);
    PhaseScheduler renamed_phase;
    ASSERT_EQ(renamed_phase.compile({"Q"}, {{"a", "Q", {}}, {"b", "Q", {}}}), ScheduleResult::Ok);
    RunPhase(renamed_phase, 0);
    EXPECT_NE(renamed_phase.execution_trace_hash(), original_hash);
    PhaseScheduler renamed_task;
    ASSERT_EQ(renamed_task.compile({"P"}, {{"a", "P", {}}, {"c", "P", {}}}), ScheduleResult::Ok);
    RunPhase(renamed_task, 0);
    EXPECT_NE(renamed_task.execution_trace_hash(), original_hash);
}

TEST(ModuleLifecycleTest, IdentifiersAreBoundedAsciiAndInvalidDeclarationsDoNotRegister) {
    const std::vector<std::string> invalid{"",
                                           "has space",
                                           "slash/name",
                                           std::string(129, 'a'),
                                           std::string("nul\0tail", 8),
                                           std::string(1, '\xff')};
    for (const auto& id : invalid) {
        EXPECT_FALSE(Luminumbra::IsScheduleIdentifier(id));
        ModuleRegistry registry;
        EXPECT_EQ(registry.register_module(Module(id)), ModuleResult::InvalidIdentifier);
        EXPECT_EQ(registry.register_module(Module("a", {id})), ModuleResult::InvalidIdentifier);
        EXPECT_EQ(registry.register_module(Module("a", {}, {id})), ModuleResult::InvalidIdentifier);
        EXPECT_EQ(registry.size(), 0U);
    }
    EXPECT_TRUE(Luminumbra::IsScheduleIdentifier("Az09_.-:module"));
    EXPECT_TRUE(Luminumbra::IsScheduleIdentifier(std::string(128, 'a')));
}

TEST(ModuleLifecycleTest, SchedulerBoundsAcceptExactLimitsAndRejectExcessTransactionally) {
    PhaseScheduler scheduler;
    std::vector<std::string> phases;
    for (std::size_t index = 0; index < PhaseScheduler::MaxPhases; ++index) {
        phases.push_back("phase" + std::to_string(index));
    }
    std::vector<PhaseTask> tasks;
    for (std::size_t index = 0; index < PhaseScheduler::MaxTasks; ++index) {
        tasks.push_back({"task" + std::to_string(index), phases.front(), {}});
    }
    tasks.back().after.assign(PhaseScheduler::MaxDependencies, tasks.front().id);
    ASSERT_EQ(scheduler.compile(phases, tasks), ScheduleResult::Ok);
    const auto original = scheduler.ordered_ids();
    phases.push_back("excess");
    EXPECT_EQ(scheduler.compile(phases, tasks), ScheduleResult::LimitExceeded);
    phases.pop_back();
    tasks.back().after.push_back(tasks.front().id);
    EXPECT_EQ(scheduler.compile(phases, tasks), ScheduleResult::LimitExceeded);
    tasks.back().after.pop_back();
    tasks.push_back({"excess", phases.front(), {}});
    EXPECT_EQ(scheduler.compile(phases, tasks), ScheduleResult::LimitExceeded);
    EXPECT_EQ(scheduler.ordered_ids(), original);
}

TEST(ModuleLifecycleTest, RegistryBoundsAcceptExactLimitsAndRejectExcessWithoutMutation) {
    ModuleRegistry registry;
    ModuleDescriptor descriptor{"provider", {}, {}, nullptr, nullptr, nullptr};
    for (std::size_t index = 0; index < ModuleRegistry::MaxServices; ++index) {
        descriptor.provides.push_back("service" + std::to_string(index));
    }
    ASSERT_EQ(registry.register_module(descriptor), ModuleResult::Ok);
    auto excess = descriptor;
    excess.id = "excess";
    excess.provides.push_back("excess");
    EXPECT_EQ(registry.register_module(excess), ModuleResult::LimitExceeded);
    descriptor.id = "consumer";
    descriptor.requires_services = descriptor.provides;
    descriptor.provides.clear();
    excess = descriptor;
    excess.requires_services.push_back("excess");
    EXPECT_EQ(registry.register_module(excess), ModuleResult::LimitExceeded);
    ASSERT_EQ(registry.register_module(descriptor), ModuleResult::Ok);
    for (std::size_t index = registry.size(); index < ModuleRegistry::MaxModules; ++index) {
        ASSERT_EQ(registry.register_module(
                      {"module" + std::to_string(index), {}, {}, nullptr, nullptr, nullptr}),
                  ModuleResult::Ok);
    }
    EXPECT_EQ(registry.register_module({"excess", {}, {}, nullptr, nullptr, nullptr}),
              ModuleResult::LimitExceeded);
    EXPECT_EQ(registry.size(), ModuleRegistry::MaxModules);
    EXPECT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_EQ(registry.shutdown(), ModuleResult::Ok);
}

struct Clock {
    int ticks = 7;
};

struct Provider {
    ModuleRegistry* registry = nullptr;
    Clock clock{};
    bool succeeds = true;
    bool published = false;
};

bool PublishClock(void* data) noexcept {
    auto& provider = *static_cast<Provider*>(data);
    provider.published = provider.registry->publish("clock", provider.clock);
    return provider.succeeds;
}

struct Consumer {
    ModuleRegistry* registry = nullptr;
    int at_start = 0;
    int at_stop = 0;
};

int ReadClock(const ModuleRegistry& registry) noexcept {
    const auto* clock = registry.find_service<Clock>("clock");
    return clock ? clock->ticks : -1;
}

TEST(ModuleLifecycleTest, VersionsMustMatchTheMajorAndReachTheMinimum) {
    const Luminumbra::ModuleVersion installed{2, 3, 1};
    EXPECT_TRUE(installed.satisfies({2, 0, 0}));
    EXPECT_TRUE(installed.satisfies({2, 3, 1}));
    EXPECT_FALSE(installed.satisfies({2, 3, 2}));
    EXPECT_FALSE(installed.satisfies({2, 4, 0}));
    EXPECT_FALSE(installed.satisfies({1, 0, 0})) << "a new major version breaks its users";
    EXPECT_FALSE(installed.satisfies({3, 0, 0}));

    HookLog log;
    HookContext base{&log, 1};
    HookContext user{&log, 2};
    const auto start = [&](Luminumbra::ModuleVersion needed) {
        ModuleRegistry registry;
        // The id order alone would start the user first.
        EXPECT_EQ(registry.register_module(
                      {"a.user", {}, {}, StartHook, StopHook, &user, {}, {{"z.base", needed}}}),
                  ModuleResult::Ok);
        EXPECT_EQ(
            registry.register_module({"z.base", {}, {}, StartHook, StopHook, &base, installed}),
            ModuleResult::Ok);
        return registry.startup();
    };
    EXPECT_EQ(start({3, 0, 0}), ModuleResult::IncompatibleVersion);
    EXPECT_EQ(start({2, 4, 0}), ModuleResult::IncompatibleVersion);
    EXPECT_EQ(log.count, 0u) << "a refusal comes before every hook";
    EXPECT_EQ(start({2, 1, 0}), ModuleResult::Ok);
    ASSERT_EQ(log.count, 4u);
    EXPECT_EQ(log.entries[0], 1);
    EXPECT_EQ(log.entries[1], 2);

    ModuleRegistry missing;
    ASSERT_EQ(missing.register_module(
                  {"a.user", {}, {}, StartHook, StopHook, &user, {}, {{"z.base", {}}}}),
              ModuleResult::Ok);
    EXPECT_EQ(missing.startup(), ModuleResult::MissingModule);
    EXPECT_EQ(log.count, 4u);
}

TEST(ModuleLifecycleTest, ServicesAreTypedAndLiveOnlyWhileTheirProviderRuns) {
    ModuleRegistry registry;
    Provider provider{&registry};
    Consumer consumer{&registry};
    ASSERT_EQ(registry.register_module({"a.consumer",
                                        {},
                                        {"clock"},
                                        [](void* data) noexcept {
                                            auto& self = *static_cast<Consumer*>(data);
                                            self.at_start = ReadClock(*self.registry);
                                            return true;
                                        },
                                        [](void* data) noexcept {
                                            auto& self = *static_cast<Consumer*>(data);
                                            self.at_stop = ReadClock(*self.registry);
                                        },
                                        &consumer}),
              ModuleResult::Ok);
    ASSERT_EQ(
        registry.register_module({"z.provider", {"clock"}, {}, PublishClock, nullptr, &provider}),
        ModuleResult::Ok);
    EXPECT_FALSE(registry.publish("clock", provider.clock)) << "the provider does not run yet";

    ASSERT_EQ(registry.startup(), ModuleResult::Ok);
    EXPECT_TRUE(provider.published);
    EXPECT_EQ(consumer.at_start, 7);
    EXPECT_EQ(registry.find_service<int>("clock"), nullptr) << "another type";
    EXPECT_EQ(registry.find_service<Clock>("other"), nullptr);
    EXPECT_FALSE(registry.publish("clock", provider.clock)) << "one instance only";
    EXPECT_FALSE(registry.publish("undeclared", provider.clock));

    ASSERT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_EQ(consumer.at_stop, 7) << "a consumer can still use the service while it stops";
    EXPECT_EQ(registry.find_service<Clock>("clock"), nullptr);

    provider.succeeds = false;
    EXPECT_EQ(registry.startup(), ModuleResult::StartupFailed);
    EXPECT_EQ(registry.find_service<Clock>("clock"), nullptr) << "a failed start withdraws it";
}

TEST(ModuleLifecycleTest, ARunningRegistryAttachesAndDetachesOneModuleAtATime) {
    HookLog log;
    HookContext core{&log, 1};
    HookContext first{&log, 2};
    HookContext second{&log, 3};
    HookContext broken{&log, 4, false};
    ModuleRegistry registry;
    ASSERT_EQ(registry.register_module({"core", {"core"}, {}, StartHook, StopHook, &core}),
              ModuleResult::Ok);
    const ModuleDescriptor base{"base", {"base"}, {"core"}, StartHook, StopHook, &first};
    EXPECT_EQ(registry.attach(base), ModuleResult::Busy) << "register it before startup instead";
    ASSERT_EQ(registry.startup(), ModuleResult::Ok);

    ASSERT_EQ(registry.attach(base), ModuleResult::Ok);
    EXPECT_EQ(registry.attach(base), ModuleResult::DuplicateId);
    EXPECT_EQ(registry.attach({"other", {}, {"absent"}, StartHook, StopHook, &broken}),
              ModuleResult::MissingService);
    EXPECT_EQ(registry.attach({"self", {"self"}, {"self"}, StartHook, StopHook, &broken}),
              ModuleResult::Cycle);
    EXPECT_EQ(log.count, 2u) << "refusals run no hook";
    EXPECT_EQ(registry.attach({"broken", {}, {}, StartHook, StopHook, &broken}),
              ModuleResult::StartupFailed);
    EXPECT_FALSE(registry.contains("broken"));
    EXPECT_TRUE(registry.running());

    ASSERT_EQ(registry.attach({"user", {}, {"base"}, StartHook, StopHook, &second}),
              ModuleResult::Ok);
    EXPECT_EQ(registry.detach("base"), ModuleResult::InUse);
    EXPECT_EQ(registry.detach("absent"), ModuleResult::Ok);
    ASSERT_EQ(registry.detach("user"), ModuleResult::Ok);
    ASSERT_EQ(registry.attach({"user", {}, {"core"}, StartHook, StopHook, &second}),
              ModuleResult::Ok);
    // Removing an earlier entry must keep the later one in the stop order.
    ASSERT_EQ(registry.detach("base"), ModuleResult::Ok);
    ASSERT_EQ(registry.shutdown(), ModuleResult::Ok);
    EXPECT_EQ(log.values(), (std::vector<int>{1, 2, 4, 3, -3, 3, -2, -3, -1}));
}

} // namespace
