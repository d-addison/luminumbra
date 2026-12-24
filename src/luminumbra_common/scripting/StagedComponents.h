#pragma once

#include "../core/DeclaredComponent.h"
#include "BoundedScript.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::scripting {

// The changes of one script call to its declared components. The script reads its own
// changes at once. The components change only in Apply, so dropping this object drops
// everything the call did. Nothing else may change the components in between.
class StagedComponents final : public BoundedScriptWorld {
public:
    // The answer must stay the same while this object is in use.
    using ExistsQuery = std::function<bool(std::uint64_t entity)>;

    StagedComponents(std::span<const std::unique_ptr<DeclaredComponent>> components,
                     ExistsQuery exists);

    Refusal Exists(std::uint64_t entity, bool& exists) override;
    Refusal Entities(std::string_view component, std::vector<std::uint64_t>& entities) override;
    Refusal Add(std::string_view component, std::uint64_t entity, bool& changed) override;
    Refusal Remove(std::string_view component, std::uint64_t entity, bool& changed) override;
    Refusal Get(std::string_view component,
                std::uint64_t entity,
                std::string_view field,
                std::optional<Value>& value) override;
    Refusal Set(std::string_view component,
                std::uint64_t entity,
                std::string_view field,
                const Value& value) override;

    // Writes every change, in component and entity order. Every change was already checked,
    // so an exception here means that the host is broken and the values are incomplete.
    void Apply();

private:
    struct Staged {
        DeclaredComponent* component = nullptr;
        // Entities that will have the component after Apply.
        std::size_t count = 0;
        // The new values, or none if the component is removed.
        std::map<std::uint64_t, std::optional<DeclaredComponent::Row>> rows;
    };

    [[nodiscard]] Staged* Find(std::string_view component) noexcept;
    // The values that the script sees now, or nullptr.
    [[nodiscard]] static const DeclaredComponent::Row* Row(const Staged& staged,
                                                           std::uint64_t entity);

    std::vector<Staged> m_components;
    ExistsQuery m_exists;
};

} // namespace Luminumbra::scripting
