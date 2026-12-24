#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace Luminumbra::scripting {

inline constexpr std::size_t kMaxBoundedScriptSourceBytes = 256U * 1024U;
inline constexpr std::size_t kMaxBoundedScriptNameBytes = 128;
// Longest string a script can hold. It keeps the cost of one instruction small.
inline constexpr std::size_t kMaxBoundedScriptStringBytes = 16U * 1024U;
inline constexpr std::uint64_t kMinBoundedScriptAllocationBytes = 64U * 1024U;
inline constexpr std::uint64_t kMaxBoundedScriptAllocationBytes = 64U * 1024U * 1024U;

struct BoundedScriptLimits {
    // VM instructions, plus one for each value that `pairs` sorts.
    std::uint64_t steps = 100'000;
    // All bytes that one call allocates. Freed memory is not given back, so the total does
    // not depend on when a collector would run.
    std::uint64_t allocation_bytes = 1024U * 1024U;
};

enum class BoundedScriptStatus : std::uint8_t {
    Succeeded,
    RuntimeError,
    BudgetExceeded,
    MemoryExceeded,
    // The host failed, not the script: the process is out of memory, or this build does not
    // count allocations like the others. Peers can disagree, so the session must stop.
    HostFault
};

using BoundedScriptValue = std::variant<std::monostate, bool, double, std::string>;

struct BoundedScriptResult {
    BoundedScriptStatus status = BoundedScriptStatus::Succeeded;
    BoundedScriptValue value;
    // "name:line: reason" for script failures. For people and logs only: never hash it.
    std::string message;
    std::uint64_t steps = 0;
    std::uint64_t allocated_bytes = 0;
};

// The simulation values that one call can read and change, behind the script's `world`
// table. A refusal returns a reason and becomes an error in the script, so it must follow
// only from state that all peers share. An exception is a HostFault.
class BoundedScriptWorld {
public:
    // nullptr when the request was carried out.
    using Refusal = const char*;
    using Value = std::variant<bool, std::int64_t>;

    BoundedScriptWorld() = default;
    BoundedScriptWorld(const BoundedScriptWorld&) = delete;
    BoundedScriptWorld& operator=(const BoundedScriptWorld&) = delete;
    virtual ~BoundedScriptWorld() = default;

    // Whether the entity is in the world.
    virtual Refusal Exists(std::uint64_t entity, bool& exists) = 0;
    // The entities that have the component, ascending.
    virtual Refusal Entities(std::string_view component, std::vector<std::uint64_t>& entities) = 0;
    // Leaves `changed` false if the entity is gone or already has the component.
    virtual Refusal Add(std::string_view component, std::uint64_t entity, bool& changed) = 0;
    // Leaves `changed` false if the entity does not have the component.
    virtual Refusal Remove(std::string_view component, std::uint64_t entity, bool& changed) = 0;
    // Leaves `value` empty if the entity does not have the component.
    virtual Refusal Get(std::string_view component,
                        std::uint64_t entity,
                        std::string_view field,
                        std::optional<Value>& value) = 0;
    virtual Refusal Set(std::string_view component,
                        std::uint64_t entity,
                        std::string_view field,
                        const Value& value) = 0;
};

// One package's compiled script. It is immutable. Every call gets a new VM with its own
// globals, so calls and packages cannot see each other, and a script keeps nothing between
// calls. The same program, function, arguments and limits give the same status, value,
// steps and allocated bytes on every supported platform.
class BoundedScriptProgram {
public:
    // The source must return a table of functions. `name` appears in messages. A refusal
    // returns no program and sets `error` to "name:line: reason".
    [[nodiscard]] static std::optional<BoundedScriptProgram>
    Compile(std::string_view name, std::string_view source, std::string& error);

    // Runs the source, then the named function, within one set of limits.
    [[nodiscard]] BoundedScriptResult Run(const std::string& function,
                                          std::span<const std::int64_t> arguments = {},
                                          const BoundedScriptLimits& limits = {}) const;
    // The same with a `world` table. Changes that a failed call made through `world` are the
    // caller's to drop.
    [[nodiscard]] BoundedScriptResult Run(const std::string& function,
                                          std::span<const std::int64_t> arguments,
                                          const BoundedScriptLimits& limits,
                                          BoundedScriptWorld& world) const;

    [[nodiscard]] const std::string& name() const noexcept {
        return m_name;
    }
    // SHA-256 of the source, as lower-case hex.
    [[nodiscard]] const std::string& source_digest() const noexcept {
        return m_source_digest;
    }

    // Every global a script can reach, as "name" or "table.name", in a fixed order.
    [[nodiscard]] static std::span<const std::string_view> Bindings() noexcept;
    // What a call with a world can reach as well.
    [[nodiscard]] static std::span<const std::string_view> WorldBindings() noexcept;

private:
    [[nodiscard]] BoundedScriptResult RunIn(const std::string& function,
                                            std::span<const std::int64_t> arguments,
                                            const BoundedScriptLimits& limits,
                                            BoundedScriptWorld* world) const;

    BoundedScriptProgram(std::string name, std::string source_digest, std::string bytecode)
        : m_name(std::move(name))
        , m_source_digest(std::move(source_digest))
        , m_bytecode(std::move(bytecode)) {}

    std::string m_name;
    std::string m_source_digest;
    std::string m_bytecode;
};

} // namespace Luminumbra::scripting
