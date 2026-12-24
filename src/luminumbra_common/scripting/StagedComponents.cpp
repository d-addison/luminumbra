#include "StagedComponents.h"

#include <algorithm>
#include <stdexcept>

namespace Luminumbra::scripting {
namespace {

constexpr const char* kUnknownComponent = "this package does not declare that component";
constexpr const char* kUnknownField = "the component has no such field";

} // namespace

StagedComponents::StagedComponents(std::span<const std::unique_ptr<DeclaredComponent>> components,
                                   ExistsQuery exists)
    : m_exists(std::move(exists)) {
    m_components.reserve(components.size());
    for (const auto& component : components) {
        m_components.push_back({component.get(), component->rows().size(), {}});
    }
}

StagedComponents::Staged* StagedComponents::Find(std::string_view component) noexcept {
    const auto found = std::ranges::find_if(m_components, [&](const Staged& staged) {
        return staged.component->declaration().id() == component;
    });
    return found == m_components.end() ? nullptr : &*found;
}

const DeclaredComponent::Row* StagedComponents::Row(const Staged& staged, std::uint64_t entity) {
    if (const auto change = staged.rows.find(entity); change != staged.rows.end()) {
        const auto& row = change->second;
        return row ? &*row : nullptr;
    }
    const auto& rows = staged.component->rows();
    const auto current = rows.find(entity);
    return current == rows.end() ? nullptr : &current->second;
}

BoundedScriptWorld::Refusal StagedComponents::Exists(std::uint64_t entity, bool& exists) {
    exists = m_exists(entity);
    return nullptr;
}

BoundedScriptWorld::Refusal StagedComponents::Entities(std::string_view component,
                                                       std::vector<std::uint64_t>& entities) {
    const Staged* staged = Find(component);
    if (staged == nullptr) {
        return kUnknownComponent;
    }
    entities.clear();
    entities.reserve(staged->count);
    for (const auto& [entity, row] : staged->component->rows()) {
        if (!staged->rows.contains(entity)) {
            entities.push_back(entity);
        }
    }
    for (const auto& [entity, row] : staged->rows) {
        if (row) {
            entities.push_back(entity);
        }
    }
    std::ranges::sort(entities);
    return nullptr;
}

BoundedScriptWorld::Refusal
StagedComponents::Add(std::string_view component, std::uint64_t entity, bool& changed) {
    Staged* staged = Find(component);
    if (staged == nullptr) {
        return kUnknownComponent;
    }
    if (Row(*staged, entity) != nullptr || !m_exists(entity)) {
        return nullptr;
    }
    const ComponentDeclaration& declaration = staged->component->declaration();
    if (staged->count >= declaration.max_entities()) {
        return "the component has no room for another entity";
    }
    DeclaredComponent::Row row;
    row.reserve(declaration.fields().size());
    for (const DeclaredField& field : declaration.fields()) {
        row.push_back(field.initial);
    }
    staged->rows.insert_or_assign(entity, std::move(row));
    ++staged->count;
    changed = true;
    return nullptr;
}

BoundedScriptWorld::Refusal
StagedComponents::Remove(std::string_view component, std::uint64_t entity, bool& changed) {
    Staged* staged = Find(component);
    if (staged == nullptr) {
        return kUnknownComponent;
    }
    if (Row(*staged, entity) == nullptr) {
        return nullptr;
    }
    staged->rows.insert_or_assign(entity, std::nullopt);
    --staged->count;
    changed = true;
    return nullptr;
}

BoundedScriptWorld::Refusal StagedComponents::Get(std::string_view component,
                                                  std::uint64_t entity,
                                                  std::string_view field,
                                                  std::optional<Value>& value) {
    const Staged* staged = Find(component);
    if (staged == nullptr) {
        return kUnknownComponent;
    }
    const ComponentDeclaration& declaration = staged->component->declaration();
    const auto index = declaration.FieldIndex(field);
    if (!index) {
        return kUnknownField;
    }
    const DeclaredComponent::Row* row = Row(*staged, entity);
    if (row == nullptr) {
        value.reset();
    } else if (declaration.fields()[*index].type == DeclaredFieldType::Boolean) {
        value = Value((*row)[*index] != 0);
    } else {
        value = Value((*row)[*index]);
    }
    return nullptr;
}

BoundedScriptWorld::Refusal StagedComponents::Set(std::string_view component,
                                                  std::uint64_t entity,
                                                  std::string_view field,
                                                  const Value& value) {
    Staged* staged = Find(component);
    if (staged == nullptr) {
        return kUnknownComponent;
    }
    const ComponentDeclaration& declaration = staged->component->declaration();
    const auto index = declaration.FieldIndex(field);
    if (!index) {
        return kUnknownField;
    }
    const DeclaredField& rules = declaration.fields()[*index];
    const bool* flag = std::get_if<bool>(&value);
    if ((flag != nullptr) != (rules.type == DeclaredFieldType::Boolean)) {
        return "the value has the wrong type for this field";
    }
    const std::int64_t number =
        flag != nullptr ? static_cast<std::int64_t>(*flag) : std::get<std::int64_t>(value);
    if (number < rules.minimum || number > rules.maximum) {
        return "the value is out of range for this field";
    }
    const DeclaredComponent::Row* row = Row(*staged, entity);
    if (row == nullptr) {
        return "the entity does not have that component";
    }
    auto change = staged->rows.find(entity);
    if (change == staged->rows.end()) {
        change = staged->rows.emplace(entity, *row).first;
    }
    if (auto& values = change->second) {
        (*values)[*index] = number;
    }
    return nullptr;
}

void StagedComponents::Apply() {
    const auto require = [](bool done) {
        if (!done) {
            throw std::logic_error("A checked script change was refused");
        }
    };
    for (Staged& staged : m_components) {
        DeclaredComponent& component = *staged.component;
        // First, so that an entity can take the place of a removed one.
        for (const auto& [entity, row] : staged.rows) {
            if (!row && component.rows().contains(entity)) {
                require(component.Remove(entity));
            }
        }
        for (const auto& [entity, row] : staged.rows) {
            if (!row) {
                continue;
            }
            if (!component.rows().contains(entity)) {
                require(component.Add(entity));
            }
            for (std::size_t field = 0; field < row->size(); ++field) {
                require(component.Set(entity, field, (*row)[field]));
            }
        }
        staged.rows.clear();
    }
}

} // namespace Luminumbra::scripting
