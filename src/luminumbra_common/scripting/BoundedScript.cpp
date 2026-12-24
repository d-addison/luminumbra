#include "BoundedScript.h"

#include "../authoring/PrefabDigest.h"
#include "../core/DeterministicScriptMath.h"

#include <Luau/Ast.h>
#include <Luau/BytecodeBuilder.h>
#include <Luau/Compiler.h>
#include <Luau/Parser.h>
#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <vector>

namespace Luminumbra::scripting {
namespace {

constexpr std::size_t kMaxMessageBytes = 1024;
constexpr double kMaxExactInteger = 9007199254740992.0;
// Not a valid identifier, so a script cannot name it.
constexpr const char* kKeyGuard = " key";

std::string At(std::string_view name, unsigned line, std::string_view reason) {
    std::string message(name);
    message += ':';
    message += std::to_string(line);
    message += ": ";
    message += reason;
    return message;
}

// Refuses syntax whose result can differ between peers, and guards table keys.
class SourceRules final : public Luau::AstVisitor {
public:
    SourceRules(Luau::Allocator& allocator, Luau::AstNameTable& names)
        : m_allocator(allocator)
        , m_guard(names.getOrAdd(kKeyGuard)) {}

    [[nodiscard]] bool failed() const noexcept {
        return !m_reason.empty();
    }
    [[nodiscard]] unsigned line() const noexcept {
        return m_line;
    }
    [[nodiscard]] const std::string& reason() const noexcept {
        return m_reason;
    }

    bool visit(Luau::AstExprBinary* node) override {
        if (node->op == Luau::AstExprBinary::Pow) {
            Refuse(node->location, "'^' is not available; use math.pow");
        }
        return !failed();
    }
    bool visit(Luau::AstStatCompoundAssign* node) override {
        if (node->op == Luau::AstExprBinary::Pow) {
            Refuse(node->location, "'^=' is not available; use math.pow");
        }
        return !failed();
    }
    bool visit(Luau::AstExprInterpString* node) override {
        Refuse(node->location, "interpolated strings are not available; use '..'");
        return false;
    }
    bool visit(Luau::AstExprConstantString* node) override {
        if (node->value.size > kMaxBoundedScriptStringBytes) {
            Refuse(node->location, "a string is too long");
        }
        return false;
    }
    bool visit(Luau::AstStatForIn* node) override {
        const Luau::AstExprCall* call =
            node->values.size == 1 ? node->values.data[0]->as<Luau::AstExprCall>() : nullptr;
        const Luau::AstExprGlobal* function =
            call != nullptr ? call->func->as<Luau::AstExprGlobal>() : nullptr;
        if (function == nullptr || (function->name != "pairs" && function->name != "ipairs")) {
            Refuse(node->location, "'for ... in' needs pairs(...) or ipairs(...)");
        }
        return !failed();
    }
    bool visit(Luau::AstStatAssign* node) override {
        for (Luau::AstExpr* target : node->vars) {
            if (auto* index = target->as<Luau::AstExprIndexExpr>()) {
                index->index = Guard(index->index);
            }
        }
        return !failed();
    }
    bool visit(Luau::AstExprTable* node) override {
        for (std::size_t index = 0; index < node->items.size; ++index) {
            Luau::AstExprTable::Item& item = node->items.data[index];
            if (item.kind == Luau::AstExprTable::Item::Kind::General) {
                item.key = Guard(item.key);
            }
        }
        return !failed();
    }

private:
    void Refuse(const Luau::Location& location, const char* reason) {
        if (!failed()) {
            m_line = location.begin.line + 1;
            m_reason = reason;
        }
    }

    // Tables and functions hash by address. As keys they would change the order and growth
    // of a table from run to run, so every written key passes through a check.
    Luau::AstExpr* Guard(Luau::AstExpr* key) {
        if (key->is<Luau::AstExprConstantNumber>() || key->is<Luau::AstExprConstantString>() ||
            key->is<Luau::AstExprConstantBool>()) {
            return key;
        }
        const Luau::Location where = key->location;
        auto** arguments =
            static_cast<Luau::AstExpr**>(m_allocator.allocate(sizeof(Luau::AstExpr*)));
        arguments[0] = key;
        return m_allocator.alloc<Luau::AstExprCall>(
            where,
            m_allocator.alloc<Luau::AstExprGlobal>(where, m_guard),
            Luau::AstArray<Luau::AstExpr*>{arguments, 1},
            false,
            false,
            Luau::AstArray<Luau::AstTypeOrPack>{},
            where);
    }

    Luau::Allocator& m_allocator;
    Luau::AstName m_guard;
    unsigned m_line = 0;
    std::string m_reason;
};

enum class Stop : std::uint8_t {
    None,
    Steps,
    Memory,
    LongString
};

struct Meter {
    BoundedScriptLimits limits;
    std::uint64_t steps = 0;
    std::uint64_t allocated = 0;
    int line = 0;
    Stop stop = Stop::None;
    bool counting = false;
    bool host_out_of_memory = false;
    bool world_failed = false;
    BoundedScriptWorld* world = nullptr;

    void Halt(Stop reason) noexcept {
        if (stop == Stop::None) {
            stop = reason;
        }
    }
};

Meter& MeterOf(lua_State* state) {
    return *static_cast<Meter*>(lua_callbacks(state)->userdata);
}

void* Allocate(void* user, void* block, std::size_t /*old_size*/, std::size_t size) {
    auto& meter = *static_cast<Meter*>(user);
    if (size == 0) {
        std::free(block);
        return nullptr;
    }
    // Once over the limit the script is lost, so refuse further growth at once. One request
    // above the whole limit is refused before it can take real memory. Internal pages are
    // smaller than the lowest limit and never reach this.
    if (meter.counting) {
        if (size > meter.limits.allocation_bytes) {
            meter.Halt(Stop::Memory);
        }
        if (meter.stop != Stop::None) {
            return nullptr;
        }
    }
    void* result = std::realloc(block, size);
    if (result == nullptr) {
        meter.host_out_of_memory = true;
    }
    return result;
}

// Counts logical sizes, not the pages behind them. The VM calls this in the middle of an
// allocation, so it only records; CountStep raises the error.
void CountAllocation(lua_State* state,
                     void* /*block*/,
                     std::size_t old_size,
                     std::size_t size,
                     std::uint8_t /*category*/,
                     int type,
                     int /*tag*/) {
    Meter& meter = MeterOf(state);
    if (!meter.counting || size <= old_size) {
        return;
    }
    meter.allocated += size - old_size;
    if (meter.allocated > meter.limits.allocation_bytes) {
        meter.Halt(Stop::Memory);
    }
    // The margin covers the string header.
    if (type == LUA_TSTRING && size > kMaxBoundedScriptStringBytes + 64) {
        meter.Halt(Stop::LongString);
    }
}

void CountStep(lua_State* state, lua_Debug* activation) {
    Meter& meter = MeterOf(state);
    if (meter.stop == Stop::None) {
        meter.line = activation->currentline;
        if (++meter.steps > meter.limits.steps) {
            meter.Halt(Stop::Steps);
        }
    }
    if (meter.stop != Stop::None) {
        lua_pushnil(state);
        lua_error(state);
    }
}

int Fail(lua_State* state, const char* message) {
    luaL_where(state, 1);
    lua_pushstring(state, message);
    lua_concat(state, 2);
    lua_error(state);
}

double Number(lua_State* state, int index) {
    luaL_checktype(state, index, LUA_TNUMBER);
    return lua_tonumber(state, index);
}

int Integer(lua_State* state, int index) {
    const double value = Number(state, index);
    if (!(std::fabs(value) <= std::numeric_limits<int>::max()) || value != std::floor(value)) {
        Fail(state, "a whole number is expected");
    }
    return static_cast<int>(value);
}

int IntegerOr(lua_State* state, int index, int fallback) {
    return lua_isnoneornil(state, index) ? fallback : Integer(state, index);
}

std::string_view String(lua_State* state, int index) {
    luaL_checktype(state, index, LUA_TSTRING);
    std::size_t size = 0;
    const char* data = lua_tolstring(state, index, &size);
    return {data, size};
}

std::int64_t ExactInteger(lua_State* state, int index) {
    const double value = Number(state, index);
    if (!(std::fabs(value) < kMaxExactInteger) || value != std::floor(value)) {
        Fail(state, "a whole number is expected");
    }
    return static_cast<std::int64_t>(value);
}

// For functions that use C++ memory. Luau would report a failed allocation there as an
// error of the script.
template<lua_CFunction Function>
int Guarded(lua_State* state) {
    try {
        return Function(state);
    } catch (const std::bad_alloc&) {
        MeterOf(state).host_out_of_memory = true;
        throw;
    }
}

int KeyGuard(lua_State* state) {
    const int type = lua_type(state, 1);
    if (type != LUA_TNUMBER && type != LUA_TSTRING && type != LUA_TBOOLEAN) {
        return Fail(state, "a table key must be a number, a string or a boolean");
    }
    lua_settop(state, 1);
    return 1;
}

int Assert(lua_State* state) {
    luaL_checkany(state, 1);
    if (lua_toboolean(state, 1) == 0) {
        return Fail(
            state, lua_type(state, 2) == LUA_TSTRING ? lua_tostring(state, 2) : "assertion failed");
    }
    return lua_gettop(state);
}

int Error(lua_State* state) {
    return Fail(state,
                lua_type(state, 1) == LUA_TSTRING ? lua_tostring(state, 1)
                                                  : "error without a message");
}

int IpairsNext(lua_State* state) {
    luaL_checktype(state, 1, LUA_TTABLE);
    const int next = Integer(state, 2) + 1;
    lua_rawgeti(state, 1, next);
    if (lua_isnil(state, -1)) {
        return 1;
    }
    lua_pushinteger(state, next);
    lua_insert(state, -2);
    return 2;
}

int Ipairs(lua_State* state) {
    luaL_checktype(state, 1, LUA_TTABLE);
    lua_pushcfunction(state, IpairsNext, "ipairs");
    lua_pushvalue(state, 1);
    lua_pushinteger(state, 0);
    return 3;
}

struct Key {
    int type = LUA_TNIL;
    double number = 0;
    std::string_view text;

    // Booleans, then numbers, then strings by byte value.
    [[nodiscard]] bool operator<(const Key& other) const noexcept {
        if (type != other.type) {
            return type < other.type;
        }
        return type == LUA_TSTRING ? text < other.text : number < other.number;
    }
};
static_assert(LUA_TBOOLEAN < LUA_TNUMBER && LUA_TNUMBER < LUA_TSTRING);

// Upvalues: the sorted keys and the position in them.
int PairsNext(lua_State* state) {
    luaL_checktype(state, 1, LUA_TTABLE);
    int position = lua_tointeger(state, lua_upvalueindex(2));
    for (;;) {
        lua_rawgeti(state, lua_upvalueindex(1), ++position);
        if (lua_isnil(state, -1)) {
            return 1;
        }
        lua_pushvalue(state, -1);
        lua_rawget(state, 1);
        if (!lua_isnil(state, -1)) {
            break;
        }
        // Removed since the loop started.
        lua_pop(state, 2);
    }
    lua_pushinteger(state, position);
    lua_replace(state, lua_upvalueindex(2));
    return 2;
}

int Pairs(lua_State* state) {
    luaL_checktype(state, 1, LUA_TTABLE);
    lua_settop(state, 1);
    std::vector<Key> keys;
    lua_pushnil(state);
    while (lua_next(state, 1) != 0) {
        lua_pop(state, 1);
        Key key;
        key.type = lua_type(state, -1);
        if (key.type == LUA_TSTRING) {
            key.text = String(state, -1);
        } else if (key.type == LUA_TNUMBER) {
            key.number = lua_tonumber(state, -1);
        } else {
            key.number = lua_toboolean(state, -1);
        }
        keys.push_back(key);
    }
    MeterOf(state).steps += keys.size();
    std::ranges::sort(keys, [](const Key& left, const Key& right) { return left < right; });
    lua_createtable(state, static_cast<int>(keys.size()), 0);
    int position = 0;
    for (const Key& key : keys) {
        if (key.type == LUA_TSTRING) {
            lua_pushlstring(state, key.text.data(), key.text.size());
        } else if (key.type == LUA_TNUMBER) {
            lua_pushnumber(state, key.number);
        } else {
            lua_pushboolean(state, key.number != 0);
        }
        lua_rawseti(state, -2, ++position);
    }
    lua_pushinteger(state, 0);
    lua_pushcclosure(state, PairsNext, "pairs", 2);
    lua_pushvalue(state, 1);
    return 2;
}

int Select(lua_State* state) {
    const int count = lua_gettop(state) - 1;
    if (lua_type(state, 1) == LUA_TSTRING && String(state, 1) == "#") {
        lua_pushinteger(state, count);
        return 1;
    }
    const int first = Integer(state, 1);
    if (first < 1) {
        return Fail(state, "select needs a position of 1 or more");
    }
    return first > count ? 0 : count - first + 1;
}

int Type(lua_State* state) {
    luaL_checkany(state, 1);
    lua_pushstring(state, luaL_typename(state, 1));
    return 1;
}

int ToString(lua_State* state) {
    luaL_checkany(state, 1);
    switch (lua_type(state, 1)) {
        case LUA_TNIL:
            lua_pushliteral(state, "nil");
            return 1;
        case LUA_TBOOLEAN:
            lua_pushstring(state, lua_toboolean(state, 1) != 0 ? "true" : "false");
            return 1;
        case LUA_TNUMBER:
        case LUA_TSTRING:
            lua_settop(state, 1);
            (void)lua_tostring(state, 1);
            return 1;
        default:
            // The usual text holds an address, which differs between peers.
            return Fail(state, "tostring needs a number, a string, a boolean or nil");
    }
}

double Floor(double value) noexcept {
    return std::floor(value);
}
double Ceil(double value) noexcept {
    return std::ceil(value);
}
double Abs(double value) noexcept {
    return std::fabs(value);
}
double Sign(double value) noexcept {
    return value > 0 ? 1.0 : (value < 0 ? -1.0 : 0.0);
}
double Min(double left, double right) noexcept {
    return right < left ? right : left;
}
double Max(double left, double right) noexcept {
    return right > left ? right : left;
}

template<double (*Function)(double) noexcept>
int Unary(lua_State* state) {
    lua_pushnumber(state, Function(Number(state, 1)));
    return 1;
}

template<double (*Function)(double, double) noexcept>
int Binary(lua_State* state) {
    const double left = Number(state, 1);
    lua_pushnumber(state, Function(left, Number(state, 2)));
    return 1;
}

int Clamp(lua_State* state) {
    const double value = Number(state, 1);
    const double low = Number(state, 2);
    const double high = Number(state, 3);
    if (!(low <= high)) {
        return Fail(state, "clamp needs a low value that is not above the high value");
    }
    lua_pushnumber(state, Min(Max(value, low), high));
    return 1;
}

int StringByte(lua_State* state) {
    const auto text = String(state, 1);
    const int position = IntegerOr(state, 2, 1);
    if (position < 1 || static_cast<std::size_t>(position) > text.size()) {
        return 0;
    }
    lua_pushinteger(state,
                    static_cast<unsigned char>(text[static_cast<std::size_t>(position) - 1]));
    return 1;
}

int StringChar(lua_State* state) {
    std::string text;
    for (int index = 1; index <= lua_gettop(state); ++index) {
        const int value = Integer(state, index);
        if (value < 0 || value > 255) {
            return Fail(state, "string.char needs values from 0 to 255");
        }
        text += static_cast<char>(static_cast<unsigned char>(value));
    }
    lua_pushlstring(state, text.data(), text.size());
    return 1;
}

int StringLen(lua_State* state) {
    lua_pushinteger(state, static_cast<int>(String(state, 1).size()));
    return 1;
}

int StringRep(lua_State* state) {
    const auto text = String(state, 1);
    const int count = std::max(Integer(state, 2), 0);
    if (!text.empty() &&
        static_cast<std::size_t>(count) > kMaxBoundedScriptStringBytes / text.size()) {
        return Fail(state, "the string would be too long");
    }
    std::string repeated;
    repeated.reserve(text.size() * static_cast<std::size_t>(count));
    for (int index = 0; index < count && !text.empty(); ++index) {
        repeated += text;
    }
    lua_pushlstring(state, repeated.data(), repeated.size());
    return 1;
}

int StringReverse(lua_State* state) {
    std::string text(String(state, 1));
    std::ranges::reverse(text);
    lua_pushlstring(state, text.data(), text.size());
    return 1;
}

int StringSub(lua_State* state) {
    const auto text = String(state, 1);
    const auto size = static_cast<std::int64_t>(text.size());
    std::int64_t first = Integer(state, 2);
    std::int64_t last = IntegerOr(state, 3, -1);
    first = std::max<std::int64_t>(first < 0 ? size + first + 1 : first, 1);
    last = std::min(last < 0 ? size + last + 1 : last, size);
    if (first > last) {
        lua_pushliteral(state, "");
        return 1;
    }
    const auto part = text.substr(static_cast<std::size_t>(first - 1),
                                  static_cast<std::size_t>(last - first + 1));
    lua_pushlstring(state, part.data(), part.size());
    return 1;
}

std::uint64_t Entity(lua_State* state, int index) {
    const std::int64_t value = ExactInteger(state, index);
    if (value < 1) {
        Fail(state, "an entity is a whole number of 1 or more");
    }
    return static_cast<std::uint64_t>(value);
}

template<typename Request>
void AskWorld(lua_State* state, const Request& request) {
    Meter& meter = MeterOf(state);
    BoundedScriptWorld::Refusal refusal = nullptr;
    try {
        refusal = request(*meter.world);
    } catch (const std::exception&) {
        meter.world_failed = true;
        refusal = "the script host failed";
    }
    if (refusal != nullptr) {
        Fail(state, refusal);
    }
}

int WorldExists(lua_State* state) {
    const auto entity = Entity(state, 1);
    bool exists = false;
    AskWorld(state, [&](BoundedScriptWorld& world) { return world.Exists(entity, exists); });
    lua_pushboolean(state, exists);
    return 1;
}

int WorldEntities(lua_State* state) {
    const auto component = String(state, 1);
    std::vector<std::uint64_t> entities;
    AskWorld(state, [&](BoundedScriptWorld& world) { return world.Entities(component, entities); });
    MeterOf(state).steps += entities.size();
    lua_createtable(state, static_cast<int>(entities.size()), 0);
    int position = 0;
    for (const std::uint64_t entity : entities) {
        const auto number = static_cast<double>(entity);
        if (number >= kMaxExactInteger) {
            return Fail(state, "an entity is outside the exact number range");
        }
        lua_pushnumber(state, number);
        lua_rawseti(state, -2, ++position);
    }
    return 1;
}

template<BoundedScriptWorld::Refusal (BoundedScriptWorld::*Function)(
    std::string_view, std::uint64_t, bool&)>
int WorldChange(lua_State* state) {
    const auto component = String(state, 1);
    const auto entity = Entity(state, 2);
    bool changed = false;
    AskWorld(state, [&](BoundedScriptWorld& world) {
        return (world.*Function)(component, entity, changed);
    });
    lua_pushboolean(state, changed);
    return 1;
}

int WorldGet(lua_State* state) {
    const auto component = String(state, 1);
    const auto entity = Entity(state, 2);
    const auto field = String(state, 3);
    std::optional<BoundedScriptWorld::Value> value;
    AskWorld(state,
             [&](BoundedScriptWorld& world) { return world.Get(component, entity, field, value); });
    if (!value) {
        lua_pushnil(state);
    } else if (const bool* flag = std::get_if<bool>(&*value)) {
        lua_pushboolean(state, *flag);
    } else if (const auto* number = std::get_if<std::int64_t>(&*value)) {
        lua_pushnumber(state, static_cast<double>(*number));
    }
    return 1;
}

int WorldSet(lua_State* state) {
    const auto component = String(state, 1);
    const auto entity = Entity(state, 2);
    const auto field = String(state, 3);
    BoundedScriptWorld::Value value;
    if (lua_isboolean(state, 4)) {
        value = lua_toboolean(state, 4) != 0;
    } else {
        value = ExactInteger(state, 4);
    }
    AskWorld(state,
             [&](BoundedScriptWorld& world) { return world.Set(component, entity, field, value); });
    return 0;
}

struct Binding {
    std::string_view name;
    lua_CFunction function;
};

namespace ScriptMath = Luminumbra::DeterministicScriptMath;

// Not here on purpose: pcall, coroutines and metatables (a script could catch a limit or
// run code the meter does not expect), anything that loads code or reads the environment,
// a clock or random source, and string functions that depend on the C locale.
constexpr std::array kBindings{
    Binding{"assert", Assert},
    Binding{"error", Error},
    Binding{"ipairs", Ipairs},
    Binding{"pairs", Guarded<Pairs>},
    Binding{"select", Select},
    Binding{"tostring", ToString},
    Binding{"type", Type},
    Binding{"math.abs", Unary<Abs>},
    Binding{"math.atan2", Binary<ScriptMath::Atan2>},
    Binding{"math.ceil", Unary<Ceil>},
    Binding{"math.clamp", Clamp},
    Binding{"math.cos", Unary<ScriptMath::Cos>},
    Binding{"math.exp", Unary<ScriptMath::Exp>},
    Binding{"math.floor", Unary<Floor>},
    Binding{"math.log", Unary<ScriptMath::Log>},
    Binding{"math.max", Binary<Max>},
    Binding{"math.min", Binary<Min>},
    Binding{"math.pow", Binary<ScriptMath::Pow>},
    Binding{"math.sign", Unary<Sign>},
    Binding{"math.sin", Unary<ScriptMath::Sin>},
    Binding{"math.sqrt", Unary<ScriptMath::Sqrt>},
    Binding{"math.tan", Unary<ScriptMath::Tan>},
    Binding{"string.byte", StringByte},
    Binding{"string.char", Guarded<StringChar>},
    Binding{"string.len", StringLen},
    Binding{"string.rep", Guarded<StringRep>},
    Binding{"string.reverse", Guarded<StringReverse>},
    Binding{"string.sub", StringSub},
};

constexpr std::array kWorldBindings{
    Binding{"world.add", WorldChange<&BoundedScriptWorld::Add>},
    Binding{"world.entities", Guarded<WorldEntities>},
    Binding{"world.exists", WorldExists},
    Binding{"world.get", WorldGet},
    Binding{"world.remove", WorldChange<&BoundedScriptWorld::Remove>},
    Binding{"world.set", WorldSet},
};

template<std::size_t Count>
constexpr std::array<std::string_view, Count> NamesOf(const std::array<Binding, Count>& bindings) {
    std::array<std::string_view, Count> names{};
    for (std::size_t index = 0; index < Count; ++index) {
        names[index] = bindings[index].name;
    }
    return names;
}
constexpr auto kBindingNames = NamesOf(kBindings);
constexpr auto kWorldBindingNames = NamesOf(kWorldBindings);

void InstallTable(lua_State* state, std::string_view table, std::span<const Binding> bindings) {
    lua_newtable(state);
    for (const Binding& binding : bindings) {
        const auto dot = binding.name.find('.');
        if (dot != std::string_view::npos && binding.name.substr(0, dot) == table) {
            // The names are literals, so the rest of one ends with a null character.
            const char* field = binding.name.data() + dot + 1;
            lua_pushcfunction(state, binding.function, field);
            lua_setfield(state, -2, field);
        }
    }
    lua_setreadonly(state, -1, 1);
}

int InstallBindings(lua_State* state) {
    for (const Binding& binding : kBindings) {
        if (binding.name.find('.') == std::string_view::npos) {
            lua_pushcfunction(state, binding.function, binding.name.data());
            lua_setglobal(state, binding.name.data());
        }
    }
    lua_pushcfunction(state, KeyGuard, "table key");
    lua_setglobal(state, kKeyGuard);
    InstallTable(state, "math", kBindings);
    lua_setglobal(state, "math");
    InstallTable(state, "string", kBindings);
    lua_pushvalue(state, -1);
    lua_setglobal(state, "string");
    if (MeterOf(state).world != nullptr) {
        InstallTable(state, "world", kWorldBindings);
        lua_setglobal(state, "world");
    }
    // Lets a script write text:sub(1, 2).
    lua_pushliteral(state, "");
    lua_newtable(state);
    lua_pushvalue(state, -3);
    lua_setfield(state, -2, "__index");
    lua_setreadonly(state, -1, 1);
    lua_setmetatable(state, -2);
    lua_settop(state, 0);
    lua_setreadonly(state, LUA_GLOBALSINDEX, 1);
    // Otherwise the VM replaces calls such as math.sin and pairs with its own versions.
    lua_setsafeenv(state, LUA_GLOBALSINDEX, 0);
    return 0;
}

// Stack: the loaded source, the function name, then the arguments.
int CallFunction(lua_State* state) {
    const int arguments = lua_gettop(state) - 2;
    luaL_checkstack(state, arguments + 4, "arguments");
    lua_pushvalue(state, 1);
    lua_call(state, 0, 1);
    if (!lua_istable(state, -1)) {
        lua_pushliteral(state, "the script must return a table of functions");
        lua_error(state);
    }
    lua_pushvalue(state, 2);
    lua_rawget(state, -2);
    if (!lua_isfunction(state, -1)) {
        lua_pushliteral(state, "the script has no function '");
        lua_pushvalue(state, 2);
        lua_pushliteral(state, "'");
        lua_concat(state, 3);
        lua_error(state);
    }
    for (int index = 0; index < arguments; ++index) {
        lua_pushvalue(state, index + 3);
    }
    lua_call(state, arguments, 1);
    switch (lua_type(state, -1)) {
        case LUA_TNIL:
        case LUA_TBOOLEAN:
        case LUA_TNUMBER:
        case LUA_TSTRING:
            return 1;
        default:
            lua_pushliteral(state, "a function must return nil, a boolean, a number or a string");
            lua_error(state);
    }
}

BoundedScriptValue TakeValue(lua_State* state) {
    switch (lua_type(state, -1)) {
        case LUA_TBOOLEAN:
            return lua_toboolean(state, -1) != 0;
        case LUA_TNUMBER:
            return lua_tonumber(state, -1);
        case LUA_TSTRING:
            return std::string(String(state, -1));
        default:
            return std::monostate{};
    }
}

BoundedScriptResult Refused(BoundedScriptStatus status, std::string message) {
    BoundedScriptResult result;
    result.status = status;
    result.message = std::move(message);
    return result;
}

BoundedScriptResult Execute(const std::string& name,
                            const std::string& bytecode,
                            const std::string& function,
                            std::span<const std::int64_t> arguments,
                            const BoundedScriptLimits& limits,
                            BoundedScriptWorld* world) {
    Meter meter;
    meter.limits = limits;
    meter.world = world;
    const std::unique_ptr<lua_State, decltype(&lua_close)> owner(lua_newstate(Allocate, &meter),
                                                                 lua_close);
    lua_State* state = owner.get();
    if (state == nullptr) {
        return Refused(BoundedScriptStatus::HostFault, name + ": out of memory");
    }
    lua_gc(state, LUA_GCSTOP, 0);
    lua_callbacks(state)->userdata = &meter;
    lua_callbacks(state)->onallocate = CountAllocation;
    lua_callbacks(state)->debugstep = CountStep;

    lua_pushcfunction(state, InstallBindings, "bindings");
    if (lua_pcall(state, 0, 0, 0) != LUA_OK ||
        luau_load(state, ("=" + name).c_str(), bytecode.data(), bytecode.size(), 0) != LUA_OK) {
        return Refused(BoundedScriptStatus::HostFault, name + ": the script could not be loaded");
    }
    lua_pushcfunction(state, CallFunction, "call");
    lua_insert(state, 1);
    lua_pushlstring(state, function.data(), function.size());
    for (const std::int64_t argument : arguments) {
        lua_pushnumber(state, static_cast<double>(argument));
    }
    lua_singlestep(state, 1);
    meter.counting = true;
    const int status = lua_pcall(state, 2 + static_cast<int>(arguments.size()), 1, 0);
    meter.counting = false;

    BoundedScriptResult result;
    result.steps = meter.steps;
    result.allocated_bytes = meter.allocated;
    const auto fail = [&](BoundedScriptStatus reason, std::string message) {
        result.status = reason;
        result.message = std::move(message);
    };
    const auto line = static_cast<unsigned>(std::max(meter.line, 0));
    // The meter decides first. Work after the last instruction can also pass a limit.
    if (meter.host_out_of_memory) {
        fail(BoundedScriptStatus::HostFault, name + ": out of memory");
    } else if (meter.world_failed) {
        fail(BoundedScriptStatus::HostFault, name + ": the script host failed");
    } else if (meter.stop == Stop::Memory) {
        fail(BoundedScriptStatus::MemoryExceeded, At(name, line, "allocation limit exceeded"));
    } else if (meter.stop == Stop::LongString) {
        fail(BoundedScriptStatus::MemoryExceeded, At(name, line, "a string is too long"));
    } else if (meter.stop == Stop::Steps || meter.steps > limits.steps) {
        fail(BoundedScriptStatus::BudgetExceeded, At(name, line, "step limit exceeded"));
    } else if (status == LUA_ERRMEM) {
        fail(BoundedScriptStatus::HostFault, name + ": out of memory");
    } else if (status != LUA_OK) {
        std::string message = lua_type(state, -1) == LUA_TSTRING ? std::string(String(state, -1))
                                                                 : std::string("the script failed");
        if (!message.starts_with(name + ":")) {
            message = name + ": " + message;
        }
        message.resize(std::min(message.size(), kMaxMessageBytes));
        fail(BoundedScriptStatus::RuntimeError, std::move(message));
    } else {
        result.value = TakeValue(state);
    }
    return result;
}

std::optional<std::string>
CompileSource(std::string_view name, std::string_view source, std::string& error) {
    try {
        Luau::Allocator allocator;
        Luau::AstNameTable names(allocator);
        Luau::ParseResult parsed =
            Luau::Parser::parse(source.data(), source.size(), names, allocator);
        if (!parsed.errors.empty()) {
            const Luau::ParseError& first = parsed.errors.front();
            error = At(name, first.getLocation().begin.line + 1, first.getMessage());
            return std::nullopt;
        }
        SourceRules rules(allocator, names);
        parsed.root->visit(&rules);
        if (rules.failed()) {
            error = At(name, rules.line(), rules.reason());
            return std::nullopt;
        }
        // "--!" comments would override the options below, and the step count with them.
        parsed.hotcomments.clear();
        Luau::CompileOptions options;
        options.optimizationLevel = 1;
        options.debugLevel = 1;
        Luau::BytecodeBuilder builder;
        Luau::compileOrThrow(builder, parsed, names, options);
        return builder.getBytecode();
    } catch (const Luau::ParseErrors& failure) {
        error = std::string(name) + ": " + failure.what();
    } catch (const Luau::ParseError& failure) {
        error = At(name, failure.getLocation().begin.line + 1, failure.getMessage());
    } catch (const Luau::CompileError& failure) {
        error = At(name, failure.getLocation().begin.line + 1, failure.what());
    }
    return std::nullopt;
}

// Allocation sizes come from the VM's own structures. docs/scripting.md says why 64-bit
// builds should agree on them. This script uses each kind once. If a
// compiler lays them out differently, or a Luau update changes them, scripts must not run:
// peers would reach the limit at different points.
constexpr std::string_view kReferenceSource = R"(
local function count(...) return select("#", ...) end
return { run = function(n)
    local list, map = {}, { a = 1, b = "two" }
    for i = 1, n do
        list[i] = { i, tostring(i) .. "x" }
        map["k" .. i] = function() return list, i end
    end
    local total = 0
    for key, value in pairs(map) do total += #key end
    local function deep(k) if k == 0 then return 0 end return 1 + deep(k - 1) end
    return total + deep(n) + count(1, 2, 3) + 7 % n
end }
)";
constexpr std::int64_t kReferenceArgument = 40;
constexpr std::uint64_t kReferenceSteps = 1328;
constexpr std::uint64_t kReferenceAllocatedBytes = 26429;

std::string CheckCounting() {
    std::string error;
    const auto bytecode = CompileSource("reference", kReferenceSource, error);
    if (!bytecode) {
        return error;
    }
    const auto result =
        Execute("reference", *bytecode, "run", {&kReferenceArgument, 1}, {}, nullptr);
    if (result.status != BoundedScriptStatus::Succeeded) {
        return result.message;
    }
    if (result.steps != kReferenceSteps || result.allocated_bytes != kReferenceAllocatedBytes) {
        return "this build counts " + std::to_string(result.steps) + " steps and " +
               std::to_string(result.allocated_bytes) + " bytes for the reference script, not " +
               std::to_string(kReferenceSteps) + " and " + std::to_string(kReferenceAllocatedBytes);
    }
    return {};
}

} // namespace

std::optional<BoundedScriptProgram>
BoundedScriptProgram::Compile(std::string_view name, std::string_view source, std::string& error) {
    error.clear();
    if (name.empty() || name.size() > kMaxBoundedScriptNameBytes ||
        !std::ranges::all_of(name, [](char value) { return value > ' ' && value <= '~'; })) {
        error = "a script name must be 1 to 128 printable characters without spaces";
        return std::nullopt;
    }
    if (source.size() > kMaxBoundedScriptSourceBytes) {
        error = std::string(name) + ": the script is larger than 256 KiB";
        return std::nullopt;
    }
    auto bytecode = CompileSource(name, source, error);
    if (!bytecode) {
        return std::nullopt;
    }
    return BoundedScriptProgram(
        std::string(name),
        Authoring::Detail::Sha256(
            {reinterpret_cast<const std::uint8_t*>(source.data()), source.size()}),
        std::move(*bytecode));
}

BoundedScriptResult BoundedScriptProgram::Run(const std::string& function,
                                              std::span<const std::int64_t> arguments,
                                              const BoundedScriptLimits& limits) const {
    return RunIn(function, arguments, limits, nullptr);
}

BoundedScriptResult BoundedScriptProgram::Run(const std::string& function,
                                              std::span<const std::int64_t> arguments,
                                              const BoundedScriptLimits& limits,
                                              BoundedScriptWorld& world) const {
    return RunIn(function, arguments, limits, &world);
}

BoundedScriptResult BoundedScriptProgram::RunIn(const std::string& function,
                                                std::span<const std::int64_t> arguments,
                                                const BoundedScriptLimits& limits,
                                                BoundedScriptWorld* world) const {
    if (limits.steps == 0 || limits.allocation_bytes < kMinBoundedScriptAllocationBytes ||
        limits.allocation_bytes > kMaxBoundedScriptAllocationBytes) {
        return Refused(BoundedScriptStatus::HostFault, m_name + ": the limits are out of range");
    }
    if (arguments.size() > 16) {
        return Refused(BoundedScriptStatus::RuntimeError, m_name + ": too many arguments");
    }
    for (const std::int64_t argument : arguments) {
        if (std::fabs(static_cast<double>(argument)) >= kMaxExactInteger) {
            return Refused(BoundedScriptStatus::RuntimeError,
                           m_name + ": an argument is outside the exact number range");
        }
    }
    try {
        static const std::string counting_fault = CheckCounting();
        if (!counting_fault.empty()) {
            return Refused(BoundedScriptStatus::HostFault, m_name + ": " + counting_fault);
        }
        return Execute(m_name, m_bytecode, function, arguments, limits, world);
    } catch (const std::exception& failure) {
        return Refused(BoundedScriptStatus::HostFault,
                       m_name + ": the script host failed: " + failure.what());
    }
}

std::span<const std::string_view> BoundedScriptProgram::Bindings() noexcept {
    return kBindingNames;
}

std::span<const std::string_view> BoundedScriptProgram::WorldBindings() noexcept {
    return kWorldBindingNames;
}

} // namespace Luminumbra::scripting
