#pragma once

// Entity components that a package declares as data, without C++.

#include "ComponentRegistry.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra {

enum class DeclaredFieldType : std::uint8_t {
    Boolean, // 0 or 1
    Integer,
    Fixed, // an integer count of 1/scale
};

struct DeclaredField {
    std::string name;
    DeclaredFieldType type = DeclaredFieldType::Integer;
    std::int64_t minimum = 0;
    std::int64_t maximum = 1;
    std::int64_t initial = 0;
    std::int64_t scale = 1;
    bool operator==(const DeclaredField&) const = default;
};

// The checked content of one component file. It does not change after Parse.
class ComponentDeclaration {
public:
    static constexpr std::size_t kMaxSourceBytes = 64u * 1024u;
    static constexpr std::size_t kMaxFields = 64;
    static constexpr std::size_t kMaxFieldNameBytes = 64;
    // At least what a save adds around the values of one component.
    static constexpr std::size_t kEnvelopeBytes = ComponentRegistry::kEnvelopeBytes;
    static constexpr std::int64_t kMaxScale = 1'000'000;
    // A script number holds every integer up to here exactly.
    static constexpr std::int64_t kMaxValue = 9'007'199'254'740'991;

    // Refuses unknown, missing and repeated keys and every number that is not an integer.
    // `error` is set only on refusal.
    [[nodiscard]] static std::optional<ComponentDeclaration> Parse(std::string_view json,
                                                                   std::string& error);

    [[nodiscard]] const std::string& id() const noexcept {
        return m_id;
    }
    // A hash of everything the file declares, except its layout and key order. Saves and
    // peers compare it, so they never read values under other rules.
    [[nodiscard]] std::uint32_t codec_version() const noexcept {
        return m_codec_version;
    }
    [[nodiscard]] bool required() const noexcept {
        return m_required;
    }
    [[nodiscard]] std::size_t max_entities() const noexcept {
        return m_max_entities;
    }
    [[nodiscard]] const std::vector<DeclaredField>& fields() const noexcept {
        return m_fields;
    }
    [[nodiscard]] std::optional<std::size_t> FieldIndex(std::string_view name) const noexcept;
    [[nodiscard]] std::size_t record_bytes() const noexcept {
        return m_record_bytes;
    }
    // With max_entities entities. All components of a session share
    // ComponentRegistry::kMaxBytes, so a package set can be checked before it runs.
    [[nodiscard]] std::size_t max_encoded_bytes() const noexcept;

private:
    ComponentDeclaration() = default;

    std::string m_id;
    std::uint32_t m_codec_version = 0;
    bool m_required = true;
    std::size_t m_max_entities = 0;
    std::vector<DeclaredField> m_fields;
    std::size_t m_record_bytes = 0;
};

// The values of one declared component, by stable entity identity. A session removes the
// values of an entity that is gone for good.
class DeclaredComponent {
public:
    // One value for each declared field, in that order.
    using Row = std::vector<std::int64_t>;

    explicit DeclaredComponent(ComponentDeclaration declaration);
    // The codec holds this address.
    DeclaredComponent(const DeclaredComponent&) = delete;
    DeclaredComponent& operator=(const DeclaredComponent&) = delete;

    [[nodiscard]] const ComponentDeclaration& declaration() const noexcept {
        return m_declaration;
    }
    // Ascending by entity.
    [[nodiscard]] const std::map<std::uint64_t, Row>& rows() const noexcept {
        return m_rows;
    }

    // Each of these changes nothing when it returns false.
    // Gives the entity the default values. False if it has some, is zero, or there is no room.
    [[nodiscard]] bool Add(std::uint64_t entity);
    [[nodiscard]] bool Remove(std::uint64_t entity);
    // False if the entity has no values or the value is out of range.
    [[nodiscard]] bool Set(std::uint64_t entity, std::size_t field, std::int64_t value);

    // For SessionModule::components. Keep this object while the module is registered.
    [[nodiscard]] ComponentCodec Codec();

private:
    static bool Encode(const void* state, const entt::registry&, std::vector<ComponentRecord>& out);
    static bool
    Validate(const void* state, std::span<const ComponentRecord> records, std::string& reason);
    static void
    Decode(void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept;
    static void Forget(void* state, std::uint64_t entity) noexcept;

    const ComponentDeclaration m_declaration;
    std::map<std::uint64_t, Row> m_rows;
};

} // namespace Luminumbra
