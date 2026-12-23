#include "Ecotope.h"

#include "../authoring/KitJson.h"
#include "../core/DeterministicRng.h"

#include <Luau/Allocator.h>
#include <Luau/Ast.h>
#include <Luau/BytecodeBuilder.h>
#include <Luau/Compiler.h>
#include <Luau/Lexer.h>
#include <Luau/ParseResult.h>
#include <Luau/Parser.h>
#include <lua.h>
#include <lualib.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>

namespace Luminumbra::World {
namespace {
using Authoring::KitJson::Json;
using Authoring::KitJson::Require;

// Reject ambient reads even when their value is unused or guarded by a nil check.
// Generalized iteration can expose the VM's hash order, including pointer keys.
struct AuthoringSubset final : Luau::AstVisitor {
    using Luau::AstVisitor::visit;

    bool visit(Luau::AstExprGlobal* expression) override {
        if (expression->name != "ecotope") {
            throw std::invalid_argument(std::string("forbidden Luau global: ") +
                                        expression->name.value);
        }
        return true;
    }

    bool visit(Luau::AstStatForIn*) override {
        throw std::invalid_argument("use numeric for loops for deterministic iteration");
    }
};

std::string Bytecode(const std::string& source) try {
    Require(source.find('\0') == std::string::npos, "embedded zero byte in Luau source");
    Luau::Allocator allocator;
    Luau::AstNameTable names(allocator);
    const auto parsed = Luau::Parser::parse(source.c_str(), source.size(), names, allocator);
    if (!parsed.errors.empty()) {
        const auto& error = parsed.errors.front();
        throw std::invalid_argument("Luau syntax error at line " +
                                    std::to_string(error.getLocation().begin.line + 1) + ": " +
                                    error.what());
    }
    AuthoringSubset subset;
    parsed.root->visit(&subset);
    Luau::BytecodeBuilder builder;
    Luau::compileOrThrow(builder, parsed, names);
    return builder.getBytecode();
} catch (const Luau::CompileError& error) {
    throw std::invalid_argument(std::string("Luau compile error: ") + error.what());
}

struct Budget {
    std::size_t available = 2 * 1024 * 1024;
    int instructions = 200000;
    bool exhausted = false;
};

void* Allocate(void* context, void* block, std::size_t oldSize, std::size_t newSize) {
    auto& budget = *static_cast<Budget*>(context);
    if (newSize == 0) {
        std::free(block);
        budget.available += oldSize;
        return nullptr;
    }
    if (newSize > budget.available + oldSize) {
        budget.exhausted = true;
        return nullptr;
    }
    void* result = std::realloc(block, newSize);
    if (result == nullptr) {
        budget.exhausted = true;
        return nullptr;
    }
    budget.available = budget.available + oldSize - newSize;
    return result;
}

void Step(lua_State* state, lua_Debug*) {
    auto& budget = *static_cast<Budget*>(lua_callbacks(state)->userdata);
    if (--budget.instructions < 0) {
        luaL_error(state, "%s", "Luau instruction budget exceeded");
    }
}

void CheckTable(lua_State* state) {
    if (lua_gettop(state) != 1 || !lua_istable(state, 1)) {
        luaL_error(state, "%s", "expected one ecotope table");
    }
}

int File(lua_State* state) {
    CheckTable(state);
    lua_getfield(state, 1, "schema");
    const bool missing = lua_isnil(state, -1);
    lua_pop(state, 1);
    if (missing) {
        lua_pushstring(state, "luminumbra.ecotope.v1");
        lua_setfield(state, 1, "schema");
    }
    return 1;
}

int Rule(lua_State* state) {
    CheckTable(state);
    for (const auto* field : {"requires", "excludes", "falloff", "writes"}) {
        lua_getfield(state, 1, field);
        const bool missing = lua_isnil(state, -1);
        lua_pop(state, 1);
        if (missing) {
            lua_newtable(state);
            lua_setfield(state, 1, field);
        }
    }
    return 1;
}

int Landmark(lua_State* state) {
    CheckTable(state);
    for (const auto* field : {"protect", "frame", "attract"}) {
        lua_getfield(state, 1, field);
        const bool missing = lua_isnil(state, -1);
        lua_pop(state, 1);
        if (missing) {
            lua_newtable(state);
            lua_setfield(state, 1, field);
        }
    }
    return 1;
}

std::uint64_t SeedWord(lua_State* state, int index) {
    luaL_checktype(state, index, LUA_TNUMBER);
    const double value = lua_tonumber(state, index);
    if (!(value >= 0 && value <= 4294967295.0 && std::trunc(value) == value)) {
        luaL_error(state, "%s", "seed and index must be unsigned 32-bit integers");
    }
    return static_cast<std::uint64_t>(value);
}

int Random(lua_State* state) {
    if (lua_gettop(state) != 2) {
        luaL_error(state, "%s", "ecotope.random requires an explicit seed and index");
    }
    const auto seed = SeedWord(state, 1);
    const auto index = SeedWord(state, 2);
    auto rng = luminumbra::core::DeterministicRng::seeded(seed, index);
    lua_pushnumber(state, static_cast<double>(rng.next_unit()));
    return 1;
}

void Install(lua_State* state, Budget& budget) {
    // A fresh, read-only main environment. No libraries, sampler or writable
    // per-thread globals from the separate gameplay host.
    lua_newtable(state);
    lua_pushcfunction(state, File, "ecotope.file");
    lua_setfield(state, -2, "file");
    lua_pushcfunction(state, Rule, "ecotope.rule");
    lua_setfield(state, -2, "rule");
    lua_pushcfunction(state, Landmark, "ecotope.landmark");
    lua_setfield(state, -2, "landmark");
    lua_pushcfunction(state, Random, "ecotope.random");
    lua_setfield(state, -2, "random");
    lua_setglobal(state, "ecotope");
    luaL_sandbox(state);
    lua_callbacks(state)->userdata = &budget;
    lua_callbacks(state)->debugstep = Step;
    lua_singlestep(state, 1);
}

// Charge expanded output, including each occurrence of shared subtables, before
// allocating host strings and containers. The final encoding also has a byte cap.
struct Output {
    std::size_t remaining;

    void charge(std::size_t size) {
        Require(size <= remaining, "Luau ecotope output exceeds 64 KiB");
        remaining -= size;
    }

    std::string string(lua_State* state, int index) {
        std::size_t length = 0;
        const char* bytes = lua_tolstring(state, index, &length);
        charge(length + 2);
        return std::string(bytes, length);
    }
};

struct Table {
    Json* value = nullptr;
    std::size_t entries = 0;

    Json& slot(lua_State* state, Output& output) {
        Require(++entries <= 64, "too many ecotope table entries");
        const int type = lua_type(state, -2);
        if (type == LUA_TSTRING) {
            if (entries == 1) {
                *value = Json::object();
            }
            Require(value->is_object(), "mixed ecotope table keys");
            return (*value)[output.string(state, -2)];
        }
        Require(type == LUA_TNUMBER && value->is_array(), "invalid ecotope list key");
        const double key = lua_tonumber(state, -2);
        Require(key >= 1 && key <= 64 && std::trunc(key) == key, "invalid ecotope list index");
        return (*value)[static_cast<std::size_t>(key) - 1];
    }
};

std::string ReadResult(lua_State* state, std::size_t limit) {
    Require(lua_gettop(state) == 1 && lua_istable(state, 1),
            "Luau must return exactly one ecotope document");
    // At most eight nested tables through a landmark spline waypoint. Each active
    // table keeps just the table and its iteration key on the Luau stack.
    constexpr std::size_t maxDepth = 8;
    std::array<Table, maxDepth> stack{};
    static_assert(2 * maxDepth + 1 <= LUA_MINSTACK);
    Json document = Json::array();
    stack.front().value = &document;
    std::size_t depth = 1;
    Output output{limit};
    lua_pushnil(state);
    while (depth != 0) {
        auto& table = stack[depth - 1];
        if (lua_next(state, -2) == 0) {
            Require(table.entries == table.value->size(), "sparse ecotope list");
            lua_pop(state, 1);
            --depth;
            continue;
        }
        output.charge(1);
        auto& slot = table.slot(state, output);
        switch (lua_type(state, -1)) {
            case LUA_TTABLE:
                Require(depth < stack.size(), "cyclic or deeply nested ecotope table");
                slot = Json::array();
                stack[depth++] = Table{&slot};
                lua_pushnil(state);
                continue;
            case LUA_TSTRING:
                slot = output.string(state, -1);
                break;
            case LUA_TNUMBER: {
                const double number = lua_tonumber(state, -1);
                Require(std::isfinite(number), "non-finite ecotope number");
                if (number >= -999999 && number <= 999999 && std::trunc(number) == number) {
                    slot = static_cast<int>(number);
                } else {
                    slot = number;
                }
                break;
            }
            default:
                throw std::invalid_argument("unsupported Luau ecotope value");
        }
        lua_pop(state, 1);
    }
    auto bytes = document.dump();
    Require(bytes.size() <= limit, "Luau ecotope output exceeds 64 KiB");
    return bytes;
}
} // namespace

std::string EcotopeRules::LowerLuau(const std::string& source) try {
    const auto code = Bytecode(source);
    Budget budget;
    std::unique_ptr<lua_State, decltype(&lua_close)> vm(lua_newstate(Allocate, &budget), lua_close);
    auto* state = vm.get();
    Require(state != nullptr, "Luau memory budget exhausted during setup");
    Install(state, budget);
    int status = luau_load(state, "=ecotope", code.data(), code.size(), 0);
    if (status == LUA_OK) {
        status = lua_pcall(state, 0, LUA_MULTRET, 0);
    }
    Require(!budget.exhausted && status != LUA_ERRMEM, "Luau memory budget exceeded");
    if (status != LUA_OK) {
        const char* diagnostic = lua_tostring(state, -1);
        throw std::invalid_argument(diagnostic != nullptr ? diagnostic : "Luau evaluation failed");
    }
    return ReadResult(state, maxFileBytes);
} catch (const Json::exception& error) {
    throw std::invalid_argument(std::string("invalid Luau ecotope output: ") + error.what());
}

} // namespace Luminumbra::World
