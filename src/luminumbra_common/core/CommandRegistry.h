#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace Luminumbra::Commands {

enum class ArgumentType {
    Bool,
    Float,
    Enum,
    String
};
using Value = std::variant<bool, float, std::string>;
enum class EntryPoint {
    Console,
    Panel,
    Shortcut,
    Headless
};
enum class Authority {
    Local,
    Authoritative
};
// The host supplies the grant, never the text parser.
enum class Permission {
    ReadOnly,
    Modify
};
struct Context {
    EntryPoint entry = EntryPoint::Headless;
    Authority authority = Authority::Local;
    Permission permission = Permission::Modify;
    std::uint64_t actor = 0; // optional host-assigned owner of a queued action
    bool operator==(const Context&) const = default;
};
enum class Status {
    Ok,
    UnknownCommand,
    InvalidInput,
    Unavailable,
    Denied,
    Failed,
    Queued
};
struct Result {
    Status status = Status::Ok;
    std::string message = {};
    std::uint64_t tick = 0;
    bool operator==(const Result&) const = default;
};
struct Availability {
    bool available = true;
    std::string reason;
};
struct Argument {
    std::string name;
    ArgumentType type = ArgumentType::String;
    bool optional = false;
    std::vector<std::string> choices = {};
    float minimum = 0;
    float maximum = 16;
};
struct Invocation {
    std::span<const Value> arguments;
    Context context;
    std::uint64_t tick = 0;
};
struct Definition {
    std::string name;
    std::string description;
    std::vector<Argument> arguments;
    Authority authority = Authority::Local;
    // Borrowed state must outlive the registry, or its module's registration.
    // Availability is a pure query.
    // Execution hooks must respect the declared permission and authority.
    void* state = nullptr;
    Availability (*available)(void*) = nullptr;
    Result (*execute)(void*, const Invocation&) = nullptr;
    Permission permission = Permission::Modify;
    std::uint64_t actor = 0; // optional host-assigned owner of a queued action
    // Generated inventories can fill one console record. Audit history stays at 4 KiB.
    bool extended_output = false;
};
struct HistoryEntry {
    std::string name;
    std::vector<std::string> arguments;
    Context context;
    Result result;
};

struct TickResults {
    bool accepted = false;
    std::vector<HistoryEntry> entries;
};

// Host-thread service. Callbacks must not throw, reenter or mutate this registry.
// A plain Seal keeps authoritative commands discoverable but disabled.
class Registry {
public:
    // All owned storage and scans are bounded: 256 definitions, 16 arguments,
    // 64 enum choices, 128-byte names, 4096-byte input and up to 8192-byte output.
    // History retains at most 128 entries, each with <=4096 input + 4096 result bytes.
    static constexpr std::size_t MaxCommands = 256;
    static constexpr std::size_t MaxArguments = 16;
    static constexpr std::size_t MaxChoices = 64;
    static constexpr std::size_t MaxName = 128;
    static constexpr std::size_t MaxInput = 4096;
    static constexpr std::size_t MaxHistory = 128;
    static constexpr std::size_t MaxOutput = 8192;
    static constexpr std::size_t MaxPending = 128;
    static constexpr std::size_t MaxModuleName = 80;

    bool Register(const Definition& definition);
    // Host thread, between callbacks. Works before and after sealing. One owner
    // registers its whole batch once: an existing owner, a taken name or any invalid
    // definition leaves the registry unchanged. Owners use [A-Za-z0-9_.:-].
    bool RegisterForModule(std::string_view module, std::span<const Definition> definitions);
    // Host thread, between callbacks. A refusal means the module must remain loaded.
    // Afterwards the registry holds no pointer into the module. Its queued commands
    // stay in admission order and finish as Unavailable. An unknown owner succeeds.
    bool UnregisterModule(std::string_view module);
    void Seal();
    // Opt in before sealing. Validated changes target the next consecutive tick.
    // ApplyTick returns final results in admission order, including availability refusals.
    bool SealForTicks(std::uint64_t completed_tick = 0);
    [[nodiscard]] TickResults ApplyTick(std::uint64_t tick);
    [[nodiscard]] TickResults ApplyTick(std::uint64_t tick,
                                        const std::function<bool(std::uint64_t)>& active);
    std::size_t PendingCount() const;
    std::uint64_t CompletedTick() const;
    // True while a command or availability callback runs.
    bool InCallback() const;
    // Rebase after the host replaces or restores its world. Queued commands belonged to
    // the previous state, so they are returned as Unavailable and never execute.
    // Refused during a callback, at the last tick or without a tick host.
    [[nodiscard]] TickResults RestartTicks(std::uint64_t completed_tick);
    static Result Tokenize(std::string_view line, std::vector<std::string>& tokens);
    Result Dispatch(std::string_view name,
                    const std::vector<std::string>& arguments = {},
                    Context context = {});
    Result Submit(std::string_view line, Context context = {});
    // Usage, description and the current refusal, if any.
    std::string Help(std::string_view name) const;
    // Also states authority and permission. Skip the availability query while
    // reporting an input error.
    std::string Help(std::string_view name, bool query_availability) const;
    std::vector<std::string> Complete(std::string_view prefix) const;
    std::vector<std::string>
    CompleteArgument(std::string_view name, std::size_t index, std::string_view prefix) const;
    // Oldest first. Only recognized dispatches with bounded input are retained,
    // including invalid/denied/unavailable results. Syntax errors are not retained.
    const std::deque<HistoryEntry>& History() const;

private:
    // Counts callbacks in progress, so an owner cannot disappear underneath one.
    class CallbackScope {
    public:
        explicit CallbackScope(int& depth)
            : m_depth(depth) {
            ++m_depth;
        }
        ~CallbackScope() {
            --m_depth;
        }
        CallbackScope(const CallbackScope&) = delete;
        CallbackScope& operator=(const CallbackScope&) = delete;

    private:
        int& m_depth;
    };
    bool Valid(const Definition& definition) const;
    Result CheckAvailability(const Definition& definition) const;
    std::string Unavailability(const Definition& definition) const;
    const Definition* Find(std::string_view name) const;
    Result Execute(const Definition& definition,
                   const std::vector<std::string>& arguments,
                   Context context);
    struct PendingCommand {
        std::size_t definition;
        // Outlives the definition when its module unloads first.
        std::string name;
        std::vector<std::string> arguments;
        std::vector<Value> values;
        Context context;
    };
    std::vector<PendingCommand> m_pending;
    std::uint64_t m_completedTick = 0;
    bool m_ticksEnabled = false;
    // Stays set after the last tick disables execution.
    bool m_tickHost = false;
    std::vector<Definition> m_definitions;
    // Parallel to m_definitions. Empty for host commands.
    std::vector<std::string> m_owners;
    std::deque<HistoryEntry> m_history;
    bool m_sealed = false;
    mutable int m_callbacks = 0;
};

} // namespace Luminumbra::Commands
