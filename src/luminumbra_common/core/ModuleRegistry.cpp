#include "ModuleRegistry.h"

#include "LifecycleGraph.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace Luminumbra {

ModuleRegistry::~ModuleRegistry() {
    shutdown();
}

ModuleResult ModuleRegistry::register_module(const ModuleDescriptor& module) {
    if (m_state != State::Ready) {
        return ModuleResult::Busy;
    }
    const auto result = validate(module);
    if (result == ModuleResult::Ok) {
        m_modules.push_back(module);
    }
    return result;
}

ModuleResult ModuleRegistry::validate(const ModuleDescriptor& module) const {
    if (m_modules.size() >= MaxModules || module.provides.size() > MaxServices ||
        module.requires_services.size() > MaxServices ||
        module.requires_modules.size() > MaxServices) {
        return ModuleResult::LimitExceeded;
    }
    if (!IsScheduleIdentifier(module.id)) {
        return ModuleResult::InvalidIdentifier;
    }
    if (std::any_of(m_modules.begin(), m_modules.end(), [&](const auto& entry) {
            return entry.id == module.id;
        })) {
        return ModuleResult::DuplicateId;
    }
    std::set<std::string> provided;
    for (const auto& service : module.provides) {
        if (!IsScheduleIdentifier(service)) {
            return ModuleResult::InvalidIdentifier;
        }
        if (!provided.insert(service).second) {
            return ModuleResult::DuplicateService;
        }
    }
    for (const auto& service : module.requires_services) {
        if (!IsScheduleIdentifier(service)) {
            return ModuleResult::InvalidIdentifier;
        }
    }
    for (const auto& required : module.requires_modules) {
        if (!IsScheduleIdentifier(required.id)) {
            return ModuleResult::InvalidIdentifier;
        }
    }
    for (const auto& entry : m_modules) {
        for (const auto& service : entry.provides) {
            if (provided.contains(service)) {
                return ModuleResult::DuplicateService;
            }
        }
    }
    return ModuleResult::Ok;
}

ModuleResult ModuleRegistry::build_order(std::vector<std::size_t>& order) const {
    std::map<std::string, std::size_t> providers;
    std::map<std::string, std::size_t> module_indices;
    for (std::size_t index = 0; index < m_modules.size(); ++index) {
        const auto& module = m_modules[index];
        module_indices.emplace(module.id, index);
        for (const auto& service : module.provides) {
            providers.emplace(service, index);
        }
    }
    std::vector<PhaseTask> tasks;
    std::vector<Contracts::SubsystemContract> contracts;
    for (const auto& module : m_modules) {
        std::set<std::string> dependencies;
        for (const auto& required : module.requires_services) {
            const auto provider = providers.find(required);
            if (provider == providers.end()) {
                return ModuleResult::MissingService;
            }
            dependencies.insert(m_modules[provider->second].id);
        }
        for (const auto& required : module.requires_modules) {
            const auto found = module_indices.find(required.id);
            if (found == module_indices.end()) {
                return ModuleResult::MissingModule;
            }
            if (!m_modules[found->second].version.satisfies(required.minimum)) {
                return ModuleResult::IncompatibleVersion;
            }
            dependencies.insert(required.id);
        }
        std::vector<std::string> after(dependencies.begin(), dependencies.end());
        contracts.push_back({module.id, "module_registry", after});
        tasks.push_back({module.id, "Startup", std::move(after)});
    }
    PhaseScheduler scheduler;
    if (scheduler.compile({"Startup"}, tasks) != ScheduleResult::Ok) {
        return ModuleResult::Cycle;
    }
    const auto& ids = scheduler.ordered_ids().front();
    const Contracts::LifecycleGraph graph(std::move(contracts));
    if (!graph.validate_startup_order(ids).ok) {
        return ModuleResult::Cycle;
    }
    order.reserve(ids.size());
    for (const auto& id : ids) {
        order.push_back(module_indices.at(id));
    }
    return ModuleResult::Ok;
}

ModuleResult ModuleRegistry::startup() {
    if (m_state == State::Running) {
        return ModuleResult::Ok;
    }
    if (m_state != State::Ready) {
        return ModuleResult::Busy;
    }
    std::vector<std::size_t> order;
    const auto result = build_order(order);
    if (result != ModuleResult::Ok) {
        return result;
    }
    // Allocate all bookkeeping before invoking hooks; no allocation can interrupt rollback.
    m_started.reserve(order.size());
    m_state = State::Starting;
    for (const auto index : order) {
        if (!start_module(index)) {
            stop_started();
            return ModuleResult::StartupFailed;
        }
    }
    m_state = State::Running;
    return ModuleResult::Ok;
}

// The caller reserves m_started, so nothing here allocates after the hook.
bool ModuleRegistry::start_module(std::size_t index) noexcept {
    const auto& module = m_modules[index];
    m_trace.record("startup", "Startup", module.id);
    m_starting = index;
    const bool started = module.startup == nullptr || module.startup(module.context);
    m_starting = MaxModules;
    if (started) {
        m_started.push_back(index);
    } else {
        std::erase_if(m_services, [&](const auto& entry) { return entry.provider == module.id; });
    }
    return started;
}

void ModuleRegistry::stop_module(std::size_t index) noexcept {
    const auto& module = m_modules[index];
    m_trace.record("shutdown", "Shutdown", module.id);
    // Its consumers have stopped. Withdraw before the hook releases the instances.
    std::erase_if(m_services, [&](const auto& entry) { return entry.provider == module.id; });
    if (module.shutdown != nullptr) {
        module.shutdown(module.context);
    }
}

void ModuleRegistry::stop_started() noexcept {
    m_state = State::Stopping;
    while (!m_started.empty()) {
        stop_module(m_started.back());
        m_started.pop_back();
    }
    m_state = State::Ready;
}

ModuleResult ModuleRegistry::attach(const ModuleDescriptor& module) {
    if (m_state != State::Running) {
        return ModuleResult::Busy;
    }
    auto result = validate(module);
    if (result != ModuleResult::Ok) {
        return result;
    }
    m_started.reserve(m_started.size() + 1);
    m_modules.push_back(module);
    // Every other module runs already, so only the new one can lack a dependency.
    std::vector<std::size_t> order;
    result = build_order(order);
    if (result == ModuleResult::Ok) {
        m_state = State::Starting;
        if (!start_module(m_modules.size() - 1)) {
            result = ModuleResult::StartupFailed;
        }
        m_state = State::Running;
    }
    if (result != ModuleResult::Ok) {
        m_modules.pop_back();
    }
    return result;
}

ModuleResult ModuleRegistry::detach(std::string_view id) {
    if (m_state != State::Running) {
        return ModuleResult::Busy;
    }
    const auto found =
        std::find_if(m_modules.begin(), m_modules.end(), [&](const auto& m) { return m.id == id; });
    if (found == m_modules.end()) {
        return ModuleResult::Ok;
    }
    const auto needs = [&](const ModuleDescriptor& other) {
        return std::any_of(other.requires_modules.begin(),
                           other.requires_modules.end(),
                           [&](const auto& required) { return required.id == id; }) ||
               std::any_of(other.requires_services.begin(),
                           other.requires_services.end(),
                           [&](const auto& service) {
                               return std::find(found->provides.begin(),
                                                found->provides.end(),
                                                service) != found->provides.end();
                           });
    };
    if (std::any_of(m_modules.begin(), m_modules.end(), needs)) {
        return ModuleResult::InUse;
    }
    const auto index = static_cast<std::size_t>(found - m_modules.begin());
    m_state = State::Stopping;
    stop_module(index);
    std::erase(m_started, index);
    for (auto& started : m_started) {
        started -= started > index ? 1 : 0;
    }
    m_modules.erase(found);
    m_state = State::Running;
    return ModuleResult::Ok;
}

bool ModuleRegistry::publish_service(std::string_view service, const void* type, void* instance) {
    for (std::size_t index = 0; index < m_modules.size(); ++index) {
        const auto& module = m_modules[index];
        if (std::find(module.provides.begin(), module.provides.end(), service) ==
            module.provides.end()) {
            continue;
        }
        const bool live = index == m_starting ||
                          (m_state == State::Running &&
                           std::find(m_started.begin(), m_started.end(), index) != m_started.end());
        if (!live || std::any_of(m_services.begin(), m_services.end(), [&](const auto& entry) {
                return entry.name == service;
            })) {
            return false;
        }
        m_services.push_back({std::string(service), type, instance, module.id});
        return true;
    }
    return false;
}

void* ModuleRegistry::find_published(std::string_view service, const void* type) const noexcept {
    for (const auto& entry : m_services) {
        if (entry.name == service) {
            return entry.type == type ? entry.instance : nullptr;
        }
    }
    return nullptr;
}

ModuleResult ModuleRegistry::shutdown() noexcept {
    if (m_state == State::Ready) {
        return ModuleResult::Ok;
    }
    if (m_state != State::Running) {
        return ModuleResult::Busy;
    }
    stop_started();
    return ModuleResult::Ok;
}

} // namespace Luminumbra
