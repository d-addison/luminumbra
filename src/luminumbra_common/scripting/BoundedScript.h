#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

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

    [[nodiscard]] const std::string& name() const noexcept {
        return m_name;
    }

    // Every global a script can reach, as "name" or "table.name", in a fixed order.
    [[nodiscard]] static std::span<const std::string_view> Bindings() noexcept;

private:
    BoundedScriptProgram(std::string name, std::string bytecode)
        : m_name(std::move(name))
        , m_bytecode(std::move(bytecode)) {}

    std::string m_name;
    std::string m_bytecode;
};

} // namespace Luminumbra::scripting
