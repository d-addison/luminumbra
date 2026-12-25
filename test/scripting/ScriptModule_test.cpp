#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/core/DeclaredComponent.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/scripting/BoundedScript.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/ScriptModule.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
// Makes the C++ allocation behind string.rep("x", 16384) fail while it is set.
std::atomic<bool>& RefuseLongString() {
    static std::atomic<bool> refuse{false};
    return refuse;
}

void* TestAllocateNoThrow(std::size_t size) noexcept {
    const bool refused = size > 16384 && size < 16500 && RefuseLongString().load();
    return refused ? nullptr : std::malloc(size == 0 ? 1 : size);
}

void* TestAllocate(std::size_t size) {
    void* block = TestAllocateNoThrow(size);
    if (block == nullptr) {
        throw std::bad_alloc();
    }
    return block;
}
} // namespace

// Every unaligned form is replaced: the library's nothrow new (used by std::stable_sort) must not
// pair with our free. The aligned forms stay entirely the library's.

void* operator new(std::size_t size) {
    return TestAllocate(size);
}
void* operator new[](std::size_t size) {
    return TestAllocate(size);
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return TestAllocateNoThrow(size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return TestAllocateNoThrow(size);
}
void operator delete(void* block) noexcept {
    std::free(block);
}
void operator delete[](void* block) noexcept {
    std::free(block);
}
void operator delete(void* block, std::size_t) noexcept {
    std::free(block);
}
void operator delete[](void* block, std::size_t) noexcept {
    std::free(block);
}
void operator delete(void* block, const std::nothrow_t&) noexcept {
    std::free(block);
}
void operator delete[](void* block, const std::nothrow_t&) noexcept {
    std::free(block);
}

namespace {

using Luminumbra::ComponentDeclaration;
using Luminumbra::scripting::BoundedScriptProgram;
using Luminumbra::world::GameSession;
using Luminumbra::world::PackageScript;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
using Luminumbra::world::ScriptModule;
using Luminumbra::world::ScriptPackage;
using Luminumbra::world::SessionModuleResult;
namespace Commands = Luminumbra::Commands;
namespace P = Luminumbra::Persistence;

constexpr Commands::Context kAuthoritative{Commands::EntryPoint::Headless,
                                           Commands::Authority::Authoritative};

constexpr std::string_view kFire = R"({
  "schema": "luminumbra.component.v1",
  "id": "camp.fire",
  "version": 1,
  "required": true,
  "max_entities": 8,
  "fields": [
    {"name": "fuel", "type": "integer", "min": 0, "max": 1000, "default": 100},
    {"name": "wet", "type": "boolean", "default": false}
  ]
})";

// A wet fire makes the task fail after it has changed every fire.
constexpr std::string_view kBurn = R"(
local M = {}
function M.tick(tick)
    local wet = false
    for _, fire in ipairs(world.entities("camp.fire")) do
        world.set("camp.fire", fire, "fuel", world.get("camp.fire", fire, "fuel") - 1)
        wet = wet or world.get("camp.fire", fire, "wet")
    end
    if wet then error("the fire is wet") end
end
function M.light(tick, entity, fuel)
    if not world.add("camp.fire", entity) then error("nothing to light") end
    world.set("camp.fire", entity, "fuel", fuel)
    if fuel == 13 then error("unlucky") end
    return "lit at " .. tick
end
function M.exhaust() return #string.rep("x", 16384) end
return M
)";

BoundedScriptProgram Compiled(std::string_view source) {
    std::string error;
    auto program = BoundedScriptProgram::Compile("camp/burn.luau", source, error);
    if (!program) {
        throw std::runtime_error(error);
    }
    return *std::move(program);
}

ScriptPackage Package(std::string function = "tick") {
    std::string error;
    auto fire = ComponentDeclaration::Parse(kFire, error);
    if (!fire) {
        throw std::runtime_error(error);
    }
    ScriptPackage package;
    package.id = "camp";
    package.components.push_back(*std::move(fire));
    PackageScript burn{"burn", Compiled(kBurn)};
    burn.task = Luminumbra::world::ScriptTask{"Behaviour", std::move(function)};
    burn.commands.push_back(
        {"camp.light", "Lights a fire.", "light", {{"entity", 1}, {"fuel", 0, 1000}}});
    burn.commands.push_back({"camp.exhaust", "Runs out of memory.", "exhaust"});
    package.scripts.push_back(std::move(burn));
    return package;
}

std::unique_ptr<ScriptModule> Module(ScriptPackage package = Package()) {
    std::string error;
    auto module = ScriptModule::Create(std::move(package), error);
    if (!module) {
        throw std::runtime_error(error);
    }
    return module;
}

void Register(GameSession& session, ScriptModule& module) {
    ASSERT_EQ(session.RegisterModule(module.id(), module.Module()), SessionModuleResult::Ok);
}

std::uint32_t Tick(GameSession& session) {
    return session.TickSimulation(session.GetSimulationClock().fixed_dt());
}

Commands::Result Command(GameSession& session, const std::string& line) {
    const auto queued = session.SubmitCommand(line, kAuthoritative);
    if (queued.status != Commands::Status::Queued) {
        return queued;
    }
    EXPECT_EQ(Tick(session), 1u);
    const auto results = session.TakeCommandResults();
    return results.empty() ? Commands::Result{Commands::Status::Failed, "no result"}
                           : results.back().result;
}

std::string Hash(GameSession& session) {
    const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
    return result.capture ? result.capture->composite : std::string{};
}

class ScriptModuleTest : public ::testing::Test {
protected:
    void SetUp() override {
        m_jobs.startup(1);
    }
    void TearDown() override {
        RefuseLongString() = false;
    }
    std::unique_ptr<GameSession> Session(ScriptModule& module, bool persistent = false) {
        auto session = std::make_unique<GameSession>(
            Luminumbra::world::OwnerContinuationOptions{.owner_continuation = !persistent});
        session->SetRootPath(m_root.root_string());
        session->SetJobSystem(&m_jobs);
        session->SetActiveRegionsEnabled(true);
        session->SetAetherStateEnabled(!persistent);
        session->SetWeatherRainEnabled(false);
        const bool opened = persistent
                                ? session->CreateWorld("Scripts", "4242", "default")
                                : session->CreateTransientWorld("Scripts", "4242", "default");
        if (!opened) {
            throw std::runtime_error(session->GetWorldOpenError());
        }
        Register(*session, module);
        return session;
    }

    Luminumbra::TestSupport::HeadlessRoot m_root;
    Luminumbra::JobSystem m_jobs;
};

TEST(ScriptPackageTest, RefusesAPackageThatContradictsItself) {
    std::string error;
    auto package = Package();
    package.id = "Camp Site";
    EXPECT_EQ(ScriptModule::Create(std::move(package), error), nullptr);
    EXPECT_NE(error.find("package id"), std::string::npos) << error;

    package = Package();
    package.scripts.push_back(package.scripts.front());
    EXPECT_EQ(ScriptModule::Create(std::move(package), error), nullptr);
    EXPECT_NE(error.find("twice"), std::string::npos) << error;

    package = Package("");
    EXPECT_EQ(ScriptModule::Create(std::move(package), error), nullptr);

    package = Package();
    package.limits.steps = 0;
    EXPECT_EQ(ScriptModule::Create(std::move(package), error), nullptr);

    package = Package();
    package.scripts[0].commands[0].arguments[1] = {"fuel", 2, 1};
    EXPECT_EQ(ScriptModule::Create(std::move(package), error), nullptr);
    EXPECT_NE(error.find("bad range"), std::string::npos) << error;
}

TEST(ScriptSessionTest, TasksChangeDeclaredValuesAndFailuresChangeNothing) {
    const auto module = Module();
    GameSession session;
    Register(session, *module);
    auto& fire = *module->Component("camp.fire");
    ASSERT_TRUE(fire.Add(1));
    ASSERT_TRUE(fire.Add(2));
    ASSERT_EQ(Tick(session), 1u);
    EXPECT_EQ(fire.rows().at(1)[0], 99);
    EXPECT_EQ(fire.rows().at(2)[0], 99);

    ASSERT_TRUE(fire.Set(2, 1, 1));
    const auto before = fire.rows();
    for (std::uint32_t failed = 1; failed < ScriptModule::kFailureLimit; ++failed) {
        ASSERT_EQ(Tick(session), 1u);
        EXPECT_EQ(fire.rows(), before);
        EXPECT_EQ(module->Failures("burn"), failed);
    }
    // One success starts the count again.
    ASSERT_TRUE(fire.Set(2, 1, 0));
    ASSERT_EQ(Tick(session), 1u);
    EXPECT_EQ(module->Failures("burn"), 0u);
    EXPECT_EQ(fire.rows().at(1)[0], 98);

    ASSERT_TRUE(fire.Set(2, 1, 1));
    for (std::uint32_t failed = 0; failed < ScriptModule::kFailureLimit; ++failed) {
        EXPECT_FALSE(module->Disabled("burn"));
        ASSERT_EQ(Tick(session), 1u);
    }
    EXPECT_TRUE(module->Disabled("burn"));
    // Disabled for good, even though it would succeed now.
    ASSERT_TRUE(fire.Set(2, 1, 0));
    ASSERT_EQ(Tick(session), 1u);
    EXPECT_EQ(fire.rows().at(1)[0], 98);
    EXPECT_EQ(session.SubmitCommand("camp.light 1 5", kAuthoritative).status,
              Commands::Status::Unavailable);
    EXPECT_FALSE(session.GetRegionSchedulerFault().has_value());
    EXPECT_EQ(session.UnregisterModule("camp"), SessionModuleResult::Ok);
}

TEST_F(ScriptModuleTest, CommandsAreAllOrNothingAndNeedALivingEntity) {
    const auto module = Module();
    auto session = Session(*module);
    auto& fire = *module->Component("camp.fire");
    const auto plant = Luminumbra::TestSupport::ClockTestPlant(session->GetRegistry(), {8, 20, 8});
    const auto id =
        session->GetRegistry().get<Luminumbra::Components::SimulationIdentityComponent>(plant).id;
    const auto object = session->SpawnGroundObject(7, 5200, 0, -1500, 1000, 0);
    ASSERT_NE(object, 0u);

    const auto unlucky = Command(*session, "camp.light " + std::to_string(id) + " 13");
    EXPECT_EQ(unlucky.status, Commands::Status::Failed);
    EXPECT_NE(unlucky.message.find("unlucky"), std::string::npos) << unlucky.message;
    EXPECT_TRUE(fire.rows().empty());
    EXPECT_EQ(module->Failures("burn"), 0u) << "A bad command must not disable the script";

    const auto lit = Command(*session, "camp.light " + std::to_string(id) + " 40");
    EXPECT_EQ(lit.status, Commands::Status::Ok) << lit.message;
    EXPECT_EQ(lit.message, "lit at " + std::to_string(lit.tick));
    // The task ran later in the same tick.
    EXPECT_EQ(fire.rows().at(id)[0], 39);
    EXPECT_EQ(Command(*session, "camp.light " + std::to_string(object) + " 50").status,
              Commands::Status::Ok);
    EXPECT_TRUE(fire.rows().contains(object));

    EXPECT_EQ(Command(*session, "camp.light 999999 40").status, Commands::Status::Failed);
    for (const char* line : {"camp.light 0 40",
                             "camp.light 1 1001",
                             "camp.light 1 1.5",
                             "camp.light 1x 40",
                             "camp.light 9007199254740992 40"}) {
        EXPECT_EQ(Command(*session, line).status, Commands::Status::InvalidInput) << line;
    }
    EXPECT_EQ(fire.rows().size(), 2u);
}

TEST_F(ScriptModuleTest, FailureCountsAreHashedAndSurviveSavesAndCheckpoints) {
    const auto module = Module(Package("missing"));
    auto session = Session(*module, true);
    const auto clean = Hash(*session);
    ASSERT_FALSE(clean.empty());
    const auto save = m_root.path() / "scripts";
    ASSERT_EQ(Tick(*session), 1u);
    ASSERT_EQ(Tick(*session), 1u);
    ASSERT_EQ(module->Failures("burn"), 2u);
    const auto two = Hash(*session);
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));

    // The count alone changes the hash.
    entt::registry none;
    const auto& components = session->RegisteredComponents();
    std::string bytes, error;
    ASSERT_TRUE(components.Encode(none, Luminumbra::ComponentScope::Required, bytes, error))
        << error;
    std::vector<Luminumbra::ComponentBlock> blocks;
    ASSERT_TRUE(Luminumbra::DecodeComponentBlocks(bytes, blocks, error)) << error;
    components.Restore(none, {});
    EXPECT_EQ(module->Failures("burn"), 0u);
    EXPECT_NE(Hash(*session), two);
    components.Restore(none, blocks);
    EXPECT_EQ(module->Failures("burn"), 2u);
    EXPECT_EQ(Hash(*session), two);

    while (!module->Disabled("burn")) {
        ASSERT_EQ(Tick(*session), 1u);
    }
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(module->Failures("burn"), 2u);
    session.reset();

    const auto source = Module(Package("missing"));
    auto host = Session(*source);
    while (!source->Disabled("burn")) {
        ASSERT_EQ(Tick(*host), 1u);
    }
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const auto received = Module(Package("missing"));
    const auto world = RuntimeCheckpoint::Restore(bytes, Session(*received), m_root.path(), report);
    ASSERT_TRUE(world) << report.error;
    EXPECT_TRUE(received->Disabled("burn"));
}

TEST_F(ScriptModuleTest, AChangedSourceStartsWithoutTheSavedFailures) {
    const auto save = m_root.path() / "scripts";
    {
        const auto broken = Module(Package("missing"));
        const auto session = Session(*broken, true);
        while (!broken->Disabled("burn")) {
            ASSERT_EQ(Tick(*session), 1u);
        }
        ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    }
    // Only the source counts, so another function name in the same source changes nothing.
    const auto same = Module();
    {
        const auto session = Session(*same, true);
        ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
        EXPECT_TRUE(same->Disabled("burn"));
        ASSERT_EQ(Tick(*session), 1u);
        EXPECT_TRUE(same->Disabled("burn"));
    }

    auto package = Package("missing");
    package.scripts.front().program = Compiled(std::string(kBurn) + "\n-- changed\n");
    const auto changed = Module(std::move(package));
    const auto session = Session(*changed, true);
    ASSERT_EQ(Tick(*session), 1u);
    ASSERT_EQ(changed->Failures("burn"), 1u);
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(changed->Failures("burn"), 0u);
    EXPECT_FALSE(changed->Disabled("burn"));
    // The script runs again, and counts from zero.
    ASSERT_EQ(Tick(*session), 1u);
    EXPECT_EQ(changed->Failures("burn"), 1u);
}

TEST_F(ScriptModuleTest, ADamagedFailureRecordIsRefused) {
    const auto module = Module(Package("missing"));
    const auto session = Session(*module);
    ASSERT_EQ(Tick(*session), 1u);
    entt::registry none;
    const auto& components = session->RegisteredComponents();
    std::string bytes, error;
    ASSERT_TRUE(components.Encode(none, Luminumbra::ComponentScope::Required, bytes, error))
        << error;
    std::vector<Luminumbra::ComponentBlock> blocks;
    ASSERT_TRUE(Luminumbra::DecodeComponentBlocks(bytes, blocks, error)) << error;
    const auto failures = std::ranges::find_if(blocks, [](const auto& block) {
        return block.id == "camp.script-failures" && !block.records.empty();
    });
    ASSERT_NE(failures, blocks.end());
    auto unchanged = blocks;
    EXPECT_TRUE(components.Admit(unchanged, error)) << error;
    failures->records.front().bytes.front() = 'G';
    EXPECT_FALSE(components.Admit(blocks, error));
}

TEST_F(ScriptModuleTest, AHostFaultStopsTheSessionInEveryKindOfWorld) {
    for (const bool regions : {false, true}) {
        SCOPED_TRACE(regions);
        for (const bool command : {false, true}) {
            SCOPED_TRACE(command);
            const auto module = Module(Package(command ? "tick" : "exhaust"));
            GameSession session;
            session.SetActiveRegionsEnabled(regions);
            Register(session, *module);
            auto& fire = *module->Component("camp.fire");
            ASSERT_TRUE(fire.Add(1));
            ASSERT_EQ(Tick(session), 1u);
            ASSERT_FALSE(session.GetRegionSchedulerFault().has_value());
            if (command) {
                ASSERT_EQ(session.SubmitCommand("camp.exhaust", kAuthoritative).status,
                          Commands::Status::Queued);
            }
            const auto before = fire.rows();
            RefuseLongString() = true;
            const auto ticked = Tick(session);
            RefuseLongString() = false;
            EXPECT_EQ(ticked, 1u);
            const auto& fault = session.GetRegionSchedulerFault();
            const std::string message = fault ? fault->message : "no fault";
            EXPECT_NE(message.find("Package 'camp', script 'burn'"), std::string::npos) << message;
            EXPECT_NE(message.find("out of memory"), std::string::npos) << message;
            EXPECT_EQ(module->Failures("burn"), 0u) << "Peers do not share this failure";
            EXPECT_EQ(fire.rows(), before);
            EXPECT_EQ(Tick(session), 0u);
            EXPECT_EQ(session.UnregisterModule("camp"), SessionModuleResult::Ok);
        }
    }
}

} // namespace
