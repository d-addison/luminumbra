#include "core/DeclaredComponent.h"
#include "scripting/BoundedScript.h"
#include "scripting/StagedComponents.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace Luminumbra::scripting;

BoundedScriptProgram Compiled(std::string_view source) {
    std::string error;
    auto program = BoundedScriptProgram::Compile("pack/main.luau", source, error);
    if (!program) {
        throw std::runtime_error(error);
    }
    return *program;
}

// Runs `body` as the only function of a package.
BoundedScriptResult RunBody(const std::string& body, const BoundedScriptLimits& limits = {}) {
    return Compiled("return { run = function(a, b)\n" + body + "\nend }").Run("run", {}, limits);
}

std::string Refusal(std::string_view source) {
    std::string error;
    EXPECT_FALSE(BoundedScriptProgram::Compile("pack/main.luau", source, error).has_value());
    return error;
}

double NumberOf(const BoundedScriptResult& result) {
    EXPECT_EQ(result.status, BoundedScriptStatus::Succeeded) << result.message;
    const double* number = std::get_if<double>(&result.value);
    EXPECT_NE(number, nullptr);
    return number != nullptr ? *number : -1.0;
}

std::string TextOf(const BoundedScriptResult& result) {
    EXPECT_EQ(result.status, BoundedScriptStatus::Succeeded) << result.message;
    const auto* text = std::get_if<std::string>(&result.value);
    EXPECT_NE(text, nullptr);
    return text != nullptr ? *text : std::string{};
}

TEST(BoundedScript, CallsANamedFunctionWithIntegerArguments) {
    const auto program = Compiled("local M = {}\n"
                                  "function M.add(a, b) return a + b end\n"
                                  "function M.nothing() end\n"
                                  "function M.yes() return true end\n"
                                  "return M");
    const std::array<std::int64_t, 2> arguments{40, -2};
    EXPECT_EQ(NumberOf(program.Run("add", arguments)), 38.0);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(program.Run("nothing").value));
    EXPECT_EQ(std::get<bool>(program.Run("yes").value), true);

    const auto missing = program.Run("absent");
    EXPECT_EQ(missing.status, BoundedScriptStatus::RuntimeError);
    EXPECT_EQ(missing.message, "pack/main.luau: the script has no function 'absent'");
    const std::array<std::int64_t, 1> inexact{(std::int64_t{1} << 53) + 1};
    EXPECT_EQ(program.Run("add", inexact).status, BoundedScriptStatus::RuntimeError);
    EXPECT_EQ(Compiled("return 1").Run("run").status, BoundedScriptStatus::RuntimeError);
    EXPECT_EQ(RunBody("return {}").status, BoundedScriptStatus::RuntimeError);
}

TEST(BoundedScript, StopsEndlessWork) {
    for (const char* body : {"while true do end",
                             "repeat until false",
                             "for i = 1, math.pow(2, 60) do end",
                             "while true do pcall = nil end"}) {
        SCOPED_TRACE(body);
        const auto result = RunBody(body);
        if (std::string_view(body).find("pcall") != std::string_view::npos) {
            EXPECT_EQ(result.status, BoundedScriptStatus::RuntimeError);
            continue;
        }
        EXPECT_EQ(result.status, BoundedScriptStatus::BudgetExceeded);
        EXPECT_EQ(result.message, "pack/main.luau:2: step limit exceeded");
        EXPECT_EQ(result.steps, BoundedScriptLimits{}.steps + 1);
    }
    // Code without a loop is counted too, and so is the body of the file.
    std::string flat = "local x = a\n";
    for (int index = 0; index < 2000; ++index) {
        flat += "x = b\n";
    }
    EXPECT_EQ(RunBody(flat, {.steps = 1000}).status, BoundedScriptStatus::BudgetExceeded);
    EXPECT_EQ(Compiled("while true do end return {}").Run("run").status,
              BoundedScriptStatus::BudgetExceeded);
    // Recursion ends at one of the two limits instead of the native stack.
    const auto recursion = RunBody("local function f(n) return 1 + f(n + 1) end return f(1)");
    EXPECT_EQ(recursion.status, BoundedScriptStatus::MemoryExceeded) << recursion.message;
}

TEST(BoundedScript, StopsMemoryExhaustion) {
    const auto tables = RunBody("local t = {}\nfor i = 1, 90000 do\nt[i] = {}\nend");
    EXPECT_EQ(tables.status, BoundedScriptStatus::MemoryExceeded);
    EXPECT_EQ(tables.message, "pack/main.luau:4: allocation limit exceeded");
    EXPECT_GT(tables.allocated_bytes, BoundedScriptLimits{}.allocation_bytes);

    // Freed values count as well, so no collector can change the result.
    EXPECT_EQ(RunBody("for i = 1, 90000 do local t = {} end").status,
              BoundedScriptStatus::MemoryExceeded);
    const auto doubled = RunBody("local s = 'x' while true do s = s .. s end");
    EXPECT_EQ(doubled.status, BoundedScriptStatus::MemoryExceeded);
    EXPECT_EQ(doubled.message, "pack/main.luau:2: a string is too long");
    EXPECT_EQ(RunBody("return ('x'):rep(1000000000)").status, BoundedScriptStatus::RuntimeError);
    // The last instruction of a function has none after it to notice the limit.
    EXPECT_EQ(RunBody("local s = ('x'):rep(9000) return s .. s").status,
              BoundedScriptStatus::MemoryExceeded);

    // The same program works again after a failure.
    const auto program = Compiled("return { fill = function(n) local t = {} for i = 1, n do "
                                  "t[i] = { i } end return #t end }");
    const std::array<std::int64_t, 1> many{90'000};
    const std::array<std::int64_t, 1> few{10};
    EXPECT_EQ(program.Run("fill", many).status, BoundedScriptStatus::MemoryExceeded);
    EXPECT_EQ(NumberOf(program.Run("fill", few)), 10.0);
}

TEST(BoundedScript, RefusesLimitsThatCannotBeKept) {
    const auto program = Compiled("return { run = function() end }");
    EXPECT_EQ(program.Run("run", {}, {.steps = 0}).status, BoundedScriptStatus::HostFault);
    EXPECT_EQ(program.Run("run", {}, {.allocation_bytes = 1024}).status,
              BoundedScriptStatus::HostFault);
    EXPECT_EQ(
        program.Run("run", {}, {.allocation_bytes = kMaxBoundedScriptAllocationBytes + 1}).status,
        BoundedScriptStatus::HostFault);
}

TEST(BoundedScript, RepeatsStepsAndAllocationsExactly) {
    const std::string body = "local t, total = {}, 0\n"
                             "for i = 1, 300 do t['k' .. i % 70] = { i, i * 3 } end\n"
                             "for key, value in pairs(t) do total += value[2] + #key end\n"
                             "return tostring(total) .. ':' .. math.floor(math.sin(1) * 1e6)";
    const auto first = RunBody(body);
    const std::string text = TextOf(first);
    // Other allocations in the process move the addresses, but not the counts.
    std::array<std::string, 16> noise;
    for (std::size_t index = 0; index < noise.size(); ++index) {
        noise[index].assign(1000 * (index + 1), 'n');
        const auto again = RunBody(body);
        EXPECT_EQ(TextOf(again), text);
        EXPECT_EQ(again.steps, first.steps);
        EXPECT_EQ(again.allocated_bytes, first.allocated_bytes);
    }
    // The limits are inclusive to the unit.
    EXPECT_EQ(RunBody(body, {.steps = first.steps}).status, BoundedScriptStatus::Succeeded);
    EXPECT_EQ(RunBody(body, {.steps = first.steps - 1}).status,
              BoundedScriptStatus::BudgetExceeded);
}

TEST(BoundedScript, KeepsNothingBetweenCallsOrPackages) {
    const auto counter = Compiled("local count = 0\n"
                                  "return { next = function() count += 1 return count end }");
    EXPECT_EQ(NumberOf(counter.Run("next")), 1.0);
    EXPECT_EQ(NumberOf(counter.Run("next")), 1.0);
    for (const char* body :
         {"shared = 1", "math.sin = nil", "string.extra = 1", "math = nil", "pairs = nil"}) {
        SCOPED_TRACE(body);
        const auto result = RunBody(body);
        EXPECT_EQ(result.status, BoundedScriptStatus::RuntimeError);
        EXPECT_TRUE(result.message.starts_with("pack/main.luau:2: ")) << result.message;
    }
}

TEST(BoundedScript, HasNoWayOutOfItsBindings) {
    for (const char* name : {"_G",       "_VERSION",       "buffer",
                             "bit32",    "collectgarbage", "coroutine",
                             "debug",    "dofile",         "gcinfo",
                             "getfenv",  "getmetatable",   "io",
                             "load",     "loadfile",       "loadstring",
                             "newproxy", "next",           "os",
                             "package",  "pcall",          "print",
                             "rawequal", "rawget",         "rawlen",
                             "rawset",   "require",        "sample_energy_field",
                             "setfenv",  "setmetatable",   "table",
                             "tonumber", "typeof",         "utf8",
                             "vector",   "world",          "xpcall"}) {
        EXPECT_EQ(TextOf(RunBody("return type(" + std::string(name) + ")")), "nil") << name;
    }
    for (const char* name : {"math.random",
                             "math.randomseed",
                             "math.noise",
                             "string.dump",
                             "string.find",
                             "string.format",
                             "string.gmatch",
                             "string.gsub",
                             "string.lower",
                             "string.match",
                             "string.pack",
                             "string.unpack",
                             "string.upper"}) {
        EXPECT_EQ(TextOf(RunBody("return type(" + std::string(name) + ")")), "nil") << name;
    }
    // An address differs between peers and shows the memory layout.
    EXPECT_EQ(RunBody("return tostring({})").status, BoundedScriptStatus::RuntimeError);
    EXPECT_EQ(RunBody("return tostring(pairs)").status, BoundedScriptStatus::RuntimeError);
    // Comments cannot change how the source is compiled.
    const std::string loop = "local n = 0 for i = 1, 50 do n += i end return n";
    const auto plain = Compiled("\nreturn { run = function() " + loop + " end }").Run("run");
    const auto tuned =
        Compiled("--!optimize 2\nreturn { run = function() " + loop + " end }").Run("run");
    EXPECT_EQ(plain.steps, tuned.steps);
    // Bytecode is never accepted as source.
    std::string error;
    EXPECT_FALSE(BoundedScriptProgram::Compile("p", std::string("\x06\x03\x01", 3), error));
}

TEST(BoundedScript, RefusesSyntaxThatPeersCouldRunDifferently) {
    EXPECT_EQ(Refusal("local x = 2\nreturn { x ^ 2 }"),
              "pack/main.luau:2: '^' is not available; use math.pow");
    EXPECT_EQ(Refusal("local x = 2\nx ^= 2\nreturn {}"),
              "pack/main.luau:2: '^=' is not available; use math.pow");
    EXPECT_NE(Refusal("return { `{1}` }").find("interpolated strings"), std::string::npos);
    EXPECT_NE(Refusal("for k in {} do end return {}").find("needs pairs"), std::string::npos);
    EXPECT_NE(Refusal("local pairs = function(t) return t end\n"
                      "for k in pairs({}) do end return {}")
                  .find("needs pairs"),
              std::string::npos);
    EXPECT_NE(Refusal("return { '" + std::string(kMaxBoundedScriptStringBytes + 1, 'x') + "' }")
                  .find("too long"),
              std::string::npos);

    for (const char* body : {"local t = {}\nt[{}] = 1",
                             "local t = {}\nt[pairs] = 1",
                             "local t =\n{ [type] = 1 }",
                             "local t, k = {},\n{} t[k], a = 1, 2"}) {
        SCOPED_TRACE(body);
        const auto result = RunBody(body);
        EXPECT_EQ(result.status, BoundedScriptStatus::RuntimeError);
        EXPECT_EQ(result.message,
                  "pack/main.luau:3: a table key must be a number, a string or a boolean");
    }
}

TEST(BoundedScript, VisitsKeysInSortedOrder) {
    EXPECT_EQ(TextOf(RunBody("local t, s = {}, ''\n"
                             "t.b = 1 t[3] = 1 t[true] = 1 t.a = 1 t[-1] = 1 t[1] = 1 t.gone = 1\n"
                             "for k in pairs(t) do s = s .. tostring(k) .. ' ' t.gone = nil end\n"
                             "return s")),
              "true -1 1 3 a b ");
    EXPECT_EQ(NumberOf(RunBody("local n = 0 for i, v in ipairs({ 5, 6, nil, 8 }) do n += i * v end "
                               "return n")),
              17.0);
    // Sorting is work and is charged.
    EXPECT_EQ(RunBody("local t = {} for i = 1, 100 do t[i] = i end\n"
                      "while true do pairs(t) end",
                      {.steps = 5000})
                  .status,
              BoundedScriptStatus::BudgetExceeded);
}

TEST(BoundedScript, ReportsFileAndLine) {
    EXPECT_TRUE(Refusal("local a = 1\nlocal = 2").starts_with("pack/main.luau:2: "));
    EXPECT_EQ(RunBody("local t = nil\nreturn t.x").message,
              "pack/main.luau:3: attempt to index nil with 'x'");
    EXPECT_EQ(RunBody("\nerror('stop here')").message, "pack/main.luau:3: stop here");
    EXPECT_EQ(RunBody("assert(false)").message, "pack/main.luau:2: assertion failed");
    EXPECT_EQ(RunBody("error({})").message, "pack/main.luau:2: error without a message");
    EXPECT_TRUE(RunBody("return math.abs('x')").message.starts_with("pack/main.luau:2: "));

    // Deep nesting is an error, not a native stack overflow.
    EXPECT_FALSE(Refusal("return " + std::string(100'000, '(')).empty());
    std::string minus = "return ";
    for (int index = 0; index < 100'000; ++index) {
        minus += "- ";
    }
    EXPECT_FALSE(Refusal(minus + "1").empty());

    std::string error;
    EXPECT_FALSE(BoundedScriptProgram::Compile("", "return {}", error).has_value());
    EXPECT_FALSE(BoundedScriptProgram::Compile("a\nb", "return {}", error).has_value());
    EXPECT_FALSE(BoundedScriptProgram::Compile(
                     "p", std::string(kMaxBoundedScriptSourceBytes + 1, ' '), error)
                     .has_value());
}

TEST(BoundedScript, ProvidesItsLibrary) {
    EXPECT_EQ(NumberOf(RunBody("return math.floor(-1.5) + math.ceil(1.2) + math.abs(-3) + "
                               "math.max(1, 2) + math.min(1, 2) + math.clamp(9, 0, 4) + "
                               "math.sign(-7) + math.sqrt(16) + math.pow(2, 10)")),
              1037.0);
    EXPECT_EQ(TextOf(RunBody("local s = 'hello'\n"
                             "return s:sub(2, -2) .. s:reverse() .. s:rep(2) .. s:len() .. "
                             "s:byte(1) .. string.char(65, 66) .. select('#', 1, nil)")),
              "ellollehhellohello5104AB2");
    EXPECT_EQ(RunBody("return math.clamp(1, 3, 2)").status, BoundedScriptStatus::RuntimeError);

    std::ifstream file(std::string(LUMINUMBRA_SOURCE_ROOT) + "/docs/scripting.md");
    const std::string guide{std::istreambuf_iterator<char>(file), {}};
    ASSERT_FALSE(guide.empty());
    for (const std::string_view name : BoundedScriptProgram::Bindings()) {
        EXPECT_EQ(TextOf(RunBody("return type(" + std::string(name) + ")")), "function") << name;
        EXPECT_NE(guide.find("`" + std::string(name) + "`"), std::string::npos) << name;
    }
    for (const std::string_view name : BoundedScriptProgram::WorldBindings()) {
        EXPECT_NE(guide.find("`" + std::string(name) + "`"), std::string::npos) << name;
    }
}

constexpr std::string_view kFire = R"({
  "schema": "luminumbra.component.v1",
  "id": "camp.fire",
  "version": 1,
  "required": true,
  "max_entities": 2,
  "fields": [
    {"name": "fuel", "type": "integer", "min": -5, "max": 9007199254740991, "default": 100},
    {"name": "lit", "type": "boolean", "default": true}
  ]
})";

// Entities 1 to 9 exist.
class BoundedScriptWorldTest : public ::testing::Test {
protected:
    BoundedScriptWorldTest() {
        std::string error;
        auto declaration = Luminumbra::ComponentDeclaration::Parse(kFire, error);
        if (!declaration) {
            throw std::runtime_error(error);
        }
        m_components.push_back(
            std::make_unique<Luminumbra::DeclaredComponent>(*std::move(declaration)));
    }
    Luminumbra::DeclaredComponent& Fire() {
        return *m_components.front();
    }
    StagedComponents Stage() {
        return StagedComponents(m_components, [](std::uint64_t entity) { return entity < 10; });
    }
    static BoundedScriptResult RunBodyIn(BoundedScriptWorld& world, const std::string& body) {
        return Compiled("return { run = function()\n" + body + "\nend }").Run("run", {}, {}, world);
    }

    std::vector<std::unique_ptr<Luminumbra::DeclaredComponent>> m_components;
};

TEST_F(BoundedScriptWorldTest, ReadsItsOwnChangesBeforeTheyAreApplied) {
    ASSERT_TRUE(Fire().Add(2));
    ASSERT_TRUE(Fire().Add(5));
    const auto before = Fire().rows();
    auto stage = Stage();
    const auto result = RunBodyIn(stage, R"(
        local id = "camp.fire"
        assert(world.exists(9) and not world.exists(10))
        assert(world.get(id, 3, "fuel") == nil)
        assert(world.remove(id, 5) and not world.remove(id, 5))
        assert(world.add(id, 1) and not world.add(id, 1) and not world.add(id, 10))
        assert(world.get(id, 1, "fuel") == 100 and world.get(id, 1, "lit") == true)
        world.set(id, 1, "fuel", 9007199254740991)
        world.set(id, 2, "lit", false)
        local list = ""
        for _, entity in ipairs(world.entities(id)) do list = list .. entity .. " " end
        return list .. world.get(id, 1, "fuel") .. tostring(world.get(id, 2, "lit"))
    )");
    EXPECT_EQ(TextOf(result), "1 2 9007199254740991false");
    EXPECT_EQ(Fire().rows(), before);
    stage.Apply();
    using Row = Luminumbra::DeclaredComponent::Row;
    EXPECT_EQ(Fire().rows(),
              (std::map<std::uint64_t, Row>{{1, {9007199254740991, 1}}, {2, {100, 0}}}));
}

TEST_F(BoundedScriptWorldTest, RefusesWhatTheDeclarationDoesNotAllow) {
    ASSERT_TRUE(Fire().Add(1));
    ASSERT_TRUE(Fire().Add(2));
    for (const char* body : {
             "world.entities('camp.smoke')",
             "world.get('camp.fire', 1, 'heat')",
             "world.set('camp.fire', 1, 'fuel', -6)",
             "world.set('camp.fire', 1, 'fuel', 1.5)",
             "world.set('camp.fire', 1, 'fuel', 0/0)",
             "world.set('camp.fire', 1, 'fuel', true)",
             "world.set('camp.fire', 1, 'lit', 1)",
             "world.set('camp.fire', 3, 'fuel', 1)",
             "world.add('camp.fire', 3)",
             "world.exists(0)",
             "world.exists(9007199254740992)",
             "world.spawn()",
             "world.get = nil",
         }) {
        auto stage = Stage();
        const auto result = RunBodyIn(stage, body);
        EXPECT_EQ(result.status, BoundedScriptStatus::RuntimeError) << body;
        EXPECT_TRUE(result.message.starts_with("pack/main.luau:")) << result.message;
    }
}

TEST_F(BoundedScriptWorldTest, CountsEveryListedEntity) {
    auto stage = Stage();
    const auto none = RunBodyIn(stage, "world.entities('camp.fire')");
    ASSERT_TRUE(Fire().Add(1));
    ASSERT_TRUE(Fire().Add(2));
    auto filled = Stage();
    const auto two = RunBodyIn(filled, "world.entities('camp.fire')");
    EXPECT_EQ(two.steps, none.steps + 2);
}

TEST_F(BoundedScriptWorldTest, AnExceptionOfTheHostIsAHostFault) {
    StagedComponents broken(m_components,
                            [](std::uint64_t) -> bool { throw std::runtime_error("broken"); });
    const auto result = RunBodyIn(broken, "return world.exists(1)");
    EXPECT_EQ(result.status, BoundedScriptStatus::HostFault);
    EXPECT_EQ(result.message, "pack/main.luau: the script host failed");
}

} // namespace
