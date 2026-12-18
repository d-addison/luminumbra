#include "LifecycleGraph.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace Luminumbra::Contracts {

void ContractResult::add_error(std::string error) {
    ok = false;
    errors.push_back(std::move(error));
}

LifecycleGraph::LifecycleGraph(std::vector<SubsystemContract> contracts)
    : m_contracts(std::move(contracts)) {
    for (const auto& contract : m_contracts) {
        m_by_name.emplace(contract.name, contract);
    }
}

ContractResult LifecycleGraph::validate_startup_order(const std::vector<std::string>& order) const {
    ContractResult result;
    std::unordered_set<std::string> seen;

    for (const std::string& name : order) {
        auto contract_it = m_by_name.find(name);
        if (contract_it == m_by_name.end()) {
            result.add_error("unknown subsystem in startup order: " + name);
            continue;
        }

        if (!seen.insert(name).second) {
            result.add_error("duplicate subsystem in startup order: " + name);
            continue;
        }

        for (const std::string& dependency : contract_it->second.depends_on) {
            if (seen.find(dependency) == seen.end()) {
                result.add_error(name + " starts before dependency " + dependency);
            }
        }
    }

    for (const auto& contract : m_contracts) {
        if (seen.find(contract.name) == seen.end()) {
            result.add_error("missing subsystem in startup order: " + contract.name);
        }
    }

    return result;
}

ContractResult
LifecycleGraph::validate_shutdown_order(const std::vector<std::string>& order) const {
    ContractResult result;
    std::unordered_set<std::string> stopped;
    std::unordered_set<std::string> all_names;

    for (const auto& contract : m_contracts) {
        all_names.insert(contract.name);
    }

    for (const std::string& name : order) {
        if (all_names.find(name) == all_names.end()) {
            result.add_error("unknown subsystem in shutdown order: " + name);
            continue;
        }

        if (!stopped.insert(name).second) {
            result.add_error("duplicate subsystem in shutdown order: " + name);
            continue;
        }

        for (const auto& contract : m_contracts) {
            if (std::find(contract.depends_on.begin(), contract.depends_on.end(), name) !=
                    contract.depends_on.end() &&
                stopped.find(contract.name) == stopped.end()) {
                result.add_error(name + " shuts down before dependent " + contract.name);
            }
        }
    }

    for (const auto& contract : m_contracts) {
        if (stopped.find(contract.name) == stopped.end()) {
            result.add_error("missing subsystem in shutdown order: " + contract.name);
        }
    }

    return result;
}

} // namespace Luminumbra::Contracts
