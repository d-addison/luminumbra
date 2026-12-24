#pragma once

#include "PhaseScheduler.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra {

struct ModuleVersion {
    std::uint32_t major_version = 1;
    std::uint32_t minor_version = 0;
    std::uint32_t patch_version = 0;

    bool operator==(const ModuleVersion&) const = default;
    // Same major version, and not older than the version asked for.
    [[nodiscard]] constexpr bool satisfies(const ModuleVersion& minimum) const noexcept {
        if (major_version != minimum.major_version)
            return false;
        if (minor_version != minimum.minor_version)
            return minor_version > minimum.minor_version;
        return patch_version >= minimum.patch_version;
    }
};

struct ModuleRequirement {
    std::string id;
    ModuleVersion minimum = {};
};

struct ModuleDescriptor {
    std::string id;
    std::vector<std::string> provides;
    std::vector<std::string> requires_services;
    // Optional hooks; context is borrowed and must outlive the registry.
    // A false startup result must release that hook's own partial resources.
    bool (*startup)(void*) noexcept = nullptr;
    void (*shutdown)(void*) noexcept = nullptr;
    void* context = nullptr;
    ModuleVersion version = {};
    // Modules that must start first, each with the oldest version that works.
    std::vector<ModuleRequirement> requires_modules = {};
};

enum class ModuleResult {
    Ok,
    Busy,
    LimitExceeded,
    InvalidIdentifier,
    DuplicateId,
    DuplicateService,
    MissingService,
    Cycle,
    StartupFailed,
    MissingModule,
    IncompatibleVersion,
    // Another registered module still needs this one or one of its services.
    InUse,
};

// Host-thread only. Single ownership: copying/moving a live registry is forbidden.
// Declarations establish lifecycle ordering. Modules own their services and may publish
// a borrowed pointer to each one.
class ModuleRegistry {
public:
    static constexpr std::size_t MaxModules = PhaseScheduler::MaxTasks;
    // Each module declares at most 256 provided and 256 required services.
    static constexpr std::size_t MaxServices = 256;

    ModuleRegistry() = default;
    ~ModuleRegistry();
    ModuleRegistry(const ModuleRegistry&) = delete;
    ModuleRegistry& operator=(const ModuleRegistry&) = delete;
    ModuleRegistry(ModuleRegistry&&) = delete;
    ModuleRegistry& operator=(ModuleRegistry&&) = delete;

    ModuleResult register_module(const ModuleDescriptor& module);
    // Validate the entire graph before any hook. On hook failure, shut down only
    // successfully started modules, in reverse order. Repeated start/stop is safe.
    ModuleResult startup();
    ModuleResult shutdown() noexcept;
    // Add one module to a running registry and start it after everything it needs. A refusal
    // or a failed startup hook leaves the registry unchanged.
    ModuleResult attach(const ModuleDescriptor& module);
    // Stop and remove one module of a running registry. An unknown id succeeds.
    ModuleResult detach(std::string_view id);
    // Make a declared service available, from the startup hook of its provider or while the
    // provider runs. The registry borrows the instance until that provider stops.
    template<typename T>
    [[nodiscard]] bool publish(std::string_view service, T& instance) {
        return publish_service(service, &service_type<T>, &instance);
    }
    // Null when the service is not published or was published as another type. Do not keep
    // the pointer after your own shutdown hook.
    template<typename T>
    [[nodiscard]] T* find_service(std::string_view service) const noexcept {
        return static_cast<T*>(find_published(service, &service_type<T>));
    }
    // Exact registered identity; callers requiring live services also check running().
    [[nodiscard]] bool contains(std::string_view id) const noexcept {
        for (const auto& module : m_modules) {
            if (module.id == id) {
                return true;
            }
        }
        return false;
    }
    bool running() const noexcept {
        return m_state == State::Running;
    }
    std::size_t size() const noexcept {
        return m_modules.size();
    }
    std::uint64_t execution_trace_hash() const noexcept {
        return m_trace.hash();
    }

private:
    enum class State {
        Ready,
        Starting,
        Running,
        Stopping
    };
    struct PublishedService {
        std::string name;
        const void* type;
        void* instance;
        std::string provider;
    };
    // Only the address matters. Not const, so that a linker cannot fold two of them.
    template<typename T>
    static inline char service_type = 0;

    ModuleResult validate(const ModuleDescriptor& module) const;
    ModuleResult build_order(std::vector<std::size_t>& order) const;
    bool start_module(std::size_t index) noexcept;
    void stop_module(std::size_t index) noexcept;
    void stop_started() noexcept;
    bool publish_service(std::string_view service, const void* type, void* instance);
    void* find_published(std::string_view service, const void* type) const noexcept;

    std::vector<ModuleDescriptor> m_modules;
    std::vector<std::size_t> m_started;
    std::vector<PublishedService> m_services;
    // The module whose startup hook runs now, or MaxModules.
    std::size_t m_starting = MaxModules;
    ExecutionTrace m_trace;
    State m_state = State::Ready;
};

} // namespace Luminumbra
