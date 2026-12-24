#include "DeclaredComponent.h"

#include "AuthorityContributor.h"
#include "IntegerPrimitives.h"

#include <algorithm>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <utility>

namespace Luminumbra {
namespace {

using Json = nlohmann::json;

constexpr std::string_view kSchema = "luminumbra.component.v1";
constexpr int kMaxDepth = 4;
// ComponentRegistry frames each record with an identity and a size.
constexpr std::size_t kRecordFrameBytes = 12;
// Its header, trailer and the longest component header.
constexpr std::size_t kEnvelopeBytes = 256;
constexpr std::size_t kMaxValueBytes = ComponentRegistry::kMaxBytes - kEnvelopeBytes;

[[noreturn]] void Refuse(const std::string& reason) {
    throw std::invalid_argument(reason);
}

Json ParseStrict(std::string_view source) {
    std::vector<std::set<std::string>> keys;
    const auto check = [&keys](int depth, Json::parse_event_t event, Json& value) {
        if (depth > kMaxDepth)
            Refuse("nested too deeply");
        if (event == Json::parse_event_t::object_start) {
            keys.emplace_back();
        } else if (event == Json::parse_event_t::object_end) {
            keys.pop_back();
        } else if (event == Json::parse_event_t::key) {
            auto key = value.get<std::string>();
            if (keys.back().contains(key))
                Refuse("repeated key '" + key + "'");
            keys.back().insert(std::move(key));
        }
        return true;
    };
    return Json::parse(source.begin(), source.end(), check);
}

void RequireKeys(const Json& object, std::initializer_list<std::string_view> names) {
    if (!object.is_object())
        Refuse("must be an object");
    for (const auto name : names) {
        if (!object.contains(name))
            Refuse("has no '" + std::string(name) + "'");
    }
    for (const auto& [key, value] : object.items()) {
        if (std::ranges::find(names, key) == names.end())
            Refuse("has an unknown key '" + key + "'");
    }
}

std::string Text(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_string())
        Refuse("'" + std::string(key) + "' must be a string");
    return value.get<std::string>();
}

bool Flag(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_boolean())
        Refuse("'" + std::string(key) + "' must be true or false");
    return value.get<bool>();
}

std::int64_t
Number(const Json& object, const char* key, std::int64_t minimum, std::int64_t maximum) {
    const auto& value = object.at(key);
    // A literal above the signed range would wrap in get<int64_t>.
    const bool fits = value.is_number_unsigned()
                          ? value.get<std::uint64_t>() <=
                                static_cast<std::uint64_t>(ComponentDeclaration::kMaxValue)
                          : value.is_number_integer();
    const auto number = fits ? value.get<std::int64_t>() : 0;
    if (!fits || number < minimum || number > maximum)
        Refuse("'" + std::string(key) + "' must be an integer from " + std::to_string(minimum) +
               " to " + std::to_string(maximum));
    return number;
}

bool ValidFieldName(std::string_view name) {
    const auto lower = [](char value) {
        return value >= 'a' && value <= 'z';
    };
    return !name.empty() && name.size() <= ComponentDeclaration::kMaxFieldNameBytes &&
           lower(name.front()) && std::ranges::all_of(name, [&](char value) {
               return lower(value) || (value >= '0' && value <= '9') || value == '_';
           });
}

DeclaredField ParseField(const Json& json) {
    if (!json.is_object() || !json.contains("type"))
        Refuse("must be an object with a 'type'");
    DeclaredField field;
    const auto type = Text(json, "type");
    if (type == "boolean") {
        RequireKeys(json, {"name", "type", "default"});
        field.type = DeclaredFieldType::Boolean;
        field.initial = Flag(json, "default") ? 1 : 0;
    } else if (type == "integer" || type == "fixed") {
        constexpr auto kLimit = ComponentDeclaration::kMaxValue;
        if (type == "fixed") {
            RequireKeys(json, {"name", "type", "scale", "min", "max", "default"});
            field.type = DeclaredFieldType::Fixed;
            field.scale = Number(json, "scale", 2, ComponentDeclaration::kMaxScale);
        } else {
            RequireKeys(json, {"name", "type", "min", "max", "default"});
        }
        field.minimum = Number(json, "min", -kLimit, kLimit);
        field.maximum = Number(json, "max", field.minimum, kLimit);
        field.initial = Number(json, "default", field.minimum, field.maximum);
    } else {
        Refuse("'type' must be boolean, integer or fixed");
    }
    field.name = Text(json, "name");
    if (!ValidFieldName(field.name))
        Refuse("'name' must be lower-case letters, digits and '_', starting with a letter");
    return field;
}

// Bytes that hold every distance from the minimum.
unsigned FieldWidth(const DeclaredField& field) {
    auto range =
        static_cast<std::uint64_t>(field.maximum) - static_cast<std::uint64_t>(field.minimum);
    unsigned width = 1;
    while (range >>= 8u)
        ++width;
    return width;
}

// The caller has checked that `bytes` holds `width` more.
std::uint64_t Take(std::string_view& bytes, unsigned width) noexcept {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(bytes[i])) << (8u * i);
    bytes.remove_prefix(width);
    return value;
}

} // namespace

std::optional<ComponentDeclaration> ComponentDeclaration::Parse(std::string_view json,
                                                                std::string& error) {
    if (json.size() > kMaxSourceBytes) {
        error =
            "component declaration is larger than " + std::to_string(kMaxSourceBytes) + " bytes";
        return std::nullopt;
    }
    std::string where = "component declaration";
    try {
        const auto document = ParseStrict(json);
        RequireKeys(document, {"schema", "id", "version", "required", "max_entities", "fields"});
        if (Text(document, "schema") != kSchema)
            Refuse("'schema' must be " + std::string(kSchema));
        ComponentDeclaration result;
        result.m_id = Text(document, "id");
        if (result.m_id.size() > ComponentCodec::kMaxIdBytes ||
            !authority_detail::ValidContributorId(result.m_id))
            Refuse("'id' must be 1 to " + std::to_string(ComponentCodec::kMaxIdBytes) +
                   " of a-z, 0-9, '_', '.', ':' and '-'");
        const auto version = Number(document, "version", 1, kMaxValue);
        result.m_required = Flag(document, "required");
        result.m_max_entities = static_cast<std::size_t>(Number(
            document, "max_entities", 1, static_cast<std::int64_t>(ComponentCodec::kMaxRecords)));
        const auto& fields = document.at("fields");
        if (!fields.is_array() || fields.size() > kMaxFields)
            Refuse("'fields' must be a list of at most " + std::to_string(kMaxFields));

        // Everything that peers must agree on, in one fixed form.
        std::string canonical = std::string(kSchema) + '\n' + result.m_id + ' ' +
                                std::to_string(version) + (result.m_required ? " 1 " : " 0 ") +
                                std::to_string(result.m_max_entities) + '\n';
        for (const auto& entry : fields) {
            where = "component declaration field " + std::to_string(result.m_fields.size() + 1);
            auto field = ParseField(entry);
            if (result.FieldIndex(field.name))
                Refuse("repeats the name '" + field.name + "'");
            canonical += field.name;
            for (const auto number : {static_cast<std::int64_t>(field.type),
                                      field.minimum,
                                      field.maximum,
                                      field.initial,
                                      field.scale})
                canonical += ' ' + std::to_string(number);
            canonical += '\n';
            result.m_record_bytes += FieldWidth(field);
            result.m_fields.push_back(std::move(field));
        }
        where = "component declaration";
        // Otherwise a script could fill a world that can no longer be saved.
        if (result.max_encoded_bytes() > kMaxValueBytes)
            Refuse("needs more than " + std::to_string(kMaxValueBytes) +
                   " bytes for 'max_entities'");
        // Zero is not a codec version.
        result.m_codec_version = std::max(
            1u, Core::Fnv1a32(canonical.data(), canonical.size(), Core::kFnv1a32StandardBasis));
        return result;
    } catch (const std::exception& failure) {
        error = where + ": " + failure.what();
        return std::nullopt;
    }
}

std::size_t ComponentDeclaration::max_encoded_bytes() const noexcept {
    return m_max_entities * (kRecordFrameBytes + m_record_bytes);
}

std::optional<std::size_t> ComponentDeclaration::FieldIndex(std::string_view name) const noexcept {
    const auto found = std::ranges::find(m_fields, name, &DeclaredField::name);
    if (found == m_fields.end())
        return std::nullopt;
    return static_cast<std::size_t>(std::distance(m_fields.begin(), found));
}

DeclaredComponent::DeclaredComponent(ComponentDeclaration declaration)
    : m_declaration(std::move(declaration)) {}

bool DeclaredComponent::Add(std::uint64_t entity) {
    if (entity == 0 || m_rows.contains(entity) || m_rows.size() >= m_declaration.max_entities())
        return false;
    Row row;
    row.reserve(m_declaration.fields().size());
    for (const auto& field : m_declaration.fields())
        row.push_back(field.initial);
    m_rows.emplace(entity, std::move(row));
    return true;
}

bool DeclaredComponent::Remove(std::uint64_t entity) {
    return m_rows.erase(entity) != 0;
}

bool DeclaredComponent::Set(std::uint64_t entity, std::size_t field, std::int64_t value) {
    const auto row = m_rows.find(entity);
    if (row == m_rows.end() || field >= m_declaration.fields().size())
        return false;
    const auto& rule = m_declaration.fields()[field];
    if (value < rule.minimum || value > rule.maximum)
        return false;
    row->second[field] = value;
    return true;
}

ComponentCodec DeclaredComponent::Codec() {
    ComponentCodec codec;
    codec.id = m_declaration.id();
    codec.version = m_declaration.codec_version();
    codec.required = m_declaration.required();
    codec.state = this;
    codec.encode = &DeclaredComponent::Encode;
    codec.decode = &DeclaredComponent::Decode;
    codec.validate_with_state = &DeclaredComponent::Validate;
    codec.forget = &DeclaredComponent::Forget;
    return codec;
}

void DeclaredComponent::Forget(void* state, std::uint64_t entity) noexcept {
    static_cast<DeclaredComponent*>(state)->m_rows.erase(entity);
}

// Each field is its distance from the minimum, little-endian, in the fewest bytes that hold
// the declared range. So every value has exactly one encoding.
bool DeclaredComponent::Encode(const void* state,
                               const entt::registry&,
                               std::vector<ComponentRecord>& out) {
    const auto& self = *static_cast<const DeclaredComponent*>(state);
    const auto& fields = self.m_declaration.fields();
    out.reserve(out.size() + self.m_rows.size());
    for (const auto& [entity, row] : self.m_rows) {
        std::string bytes;
        bytes.reserve(self.m_declaration.record_bytes());
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const auto offset =
                static_cast<std::uint64_t>(row[i]) - static_cast<std::uint64_t>(fields[i].minimum);
            for (unsigned byte = 0; byte < FieldWidth(fields[i]); ++byte)
                bytes.push_back(static_cast<char>((offset >> (8u * byte)) & 0xffu));
        }
        out.push_back({entity, std::move(bytes)});
    }
    return true;
}

// Reads the declaration only: the rows can change on another thread.
bool DeclaredComponent::Validate(const void* state,
                                 std::span<const ComponentRecord> records,
                                 std::string& reason) {
    const auto& declaration = static_cast<const DeclaredComponent*>(state)->m_declaration;
    if (records.size() > declaration.max_entities()) {
        reason = "more than " + std::to_string(declaration.max_entities()) + " entities";
        return false;
    }
    for (const auto& record : records) {
        if (record.bytes.size() != declaration.record_bytes()) {
            reason = "entity " + std::to_string(record.entity) + " has a record of the wrong size";
            return false;
        }
        std::string_view bytes = record.bytes;
        for (const auto& field : declaration.fields()) {
            const auto range = static_cast<std::uint64_t>(field.maximum) -
                               static_cast<std::uint64_t>(field.minimum);
            if (Take(bytes, FieldWidth(field)) > range) {
                reason = "entity " + std::to_string(record.entity) + " has '" + field.name +
                         "' out of range";
                return false;
            }
        }
    }
    return true;
}

void DeclaredComponent::Decode(void* state,
                               entt::registry&,
                               std::span<const ComponentRecord> records) noexcept {
    auto& self = *static_cast<DeclaredComponent*>(state);
    self.m_rows.clear();
    for (const auto& record : records) {
        std::string_view bytes = record.bytes;
        Row row;
        row.reserve(self.m_declaration.fields().size());
        for (const auto& field : self.m_declaration.fields())
            row.push_back(field.minimum +
                          static_cast<std::int64_t>(Take(bytes, FieldWidth(field))));
        self.m_rows.emplace_hint(self.m_rows.end(), record.entity, std::move(row));
    }
}

} // namespace Luminumbra
