#pragma once

#include <string>
#include <unordered_map>
#include <vector>

namespace Luminumbra::Contracts {

struct ContractResult {
    bool ok = true;
    std::vector<std::string> errors;

    void add_error(std::string error);
};

struct SubsystemContract {
    std::string name;
    std::string owner;
    std::vector<std::string> depends_on;
};

class LifecycleGraph {
public:
    explicit LifecycleGraph(std::vector<SubsystemContract> contracts);

    ContractResult validate_startup_order(const std::vector<std::string>& order) const;
    ContractResult validate_shutdown_order(const std::vector<std::string>& order) const;

private:
    std::vector<SubsystemContract> m_contracts;
    std::unordered_map<std::string, SubsystemContract> m_by_name;
};

} // namespace Luminumbra::Contracts
