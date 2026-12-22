#include "AcousticMaterialTable.h"

#include "luminumbra_common/core/JsonCompare.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client::Audio {
namespace {
using Json = nlohmann::json;
using Luminumbra::Core::JsonEquals;

[[noreturn]] void Refuse(const std::string& path, const std::string& what) {
    throw std::invalid_argument("acoustic materials: " + path + ": " + what);
}

void RequireCondition(bool condition, const std::string& path, const char* what) {
    if (!condition) {
        Refuse(path, what);
    }
}

void RequireClosedObject(const Json& value,
                         const std::string& path,
                         std::initializer_list<const char*> expected_keys) {
    RequireCondition(value.is_object(), path, "expected an object");
    for (const auto& item : value.items()) {
        const bool known = std::any_of(expected_keys.begin(),
                                       expected_keys.end(),
                                       [&](const char* key) { return item.key() == key; });
        if (!known) {
            Refuse(path, "unknown key '" + item.key() + "'");
        }
    }
    for (const char* key : expected_keys) {
        if (!value.contains(key)) {
            Refuse(path, std::string("missing key '") + key + "'");
        }
    }
}

float ParseUnitCoefficient(const Json& value, const std::string& path) {
    RequireCondition(
        value.is_number() && !value.is_boolean(), path, "expected a finite number in [0.0, 1.0]");
    const double number = value.get<double>();
    RequireCondition(std::isfinite(number), path, "expected a finite number");
    RequireCondition(number >= 0.0 && number <= 1.0, path, "value out of range [0.0, 1.0]");
    const float result = static_cast<float>(number);
    RequireCondition(std::isfinite(result), path, "expected a finite float");
    return result;
}

void ValidateExactUint(const Json& value, const std::string& path, std::uint32_t expected) {
    RequireCondition(
        value.is_number_unsigned() && !value.is_boolean(), path, "expected an unsigned integer");
    const std::uint64_t parsed = value.get<std::uint64_t>();
    RequireCondition(parsed == static_cast<std::uint64_t>(expected),
                     path,
                     "band edge differs from fixed partition");
}

AcousticBandRangeHz ParseBandRanges(const Json& value) {
    RequireClosedObject(value, "/bands", {"low_hz", "mid_hz", "high_hz"});
    const auto parse_pair = [](const Json& pair,
                               const std::string& path,
                               std::uint32_t expected_min,
                               std::uint32_t expected_max) {
        RequireCondition(pair.is_array() && pair.size() == 2u, path, "expected [min_hz, max_hz]");
        ValidateExactUint(pair[0], path + "/0", expected_min);
        ValidateExactUint(pair[1], path + "/1", expected_max);
    };

    AcousticBandRangeHz ranges;
    parse_pair(value.at("low_hz"), "/bands/low_hz", ranges.low_min_hz, ranges.low_max_hz);
    parse_pair(value.at("mid_hz"), "/bands/mid_hz", ranges.mid_min_hz, ranges.mid_max_hz);
    parse_pair(value.at("high_hz"), "/bands/high_hz", ranges.high_min_hz, ranges.high_max_hz);
    return ranges;
}

AcousticBands ParseThreeBands(const Json& value, const std::string& path) {
    RequireClosedObject(value, path, {"low", "mid", "high"});
    AcousticBands bands;
    bands.low = ParseUnitCoefficient(value.at("low"), path + "/low");
    bands.mid = ParseUnitCoefficient(value.at("mid"), path + "/mid");
    bands.high = ParseUnitCoefficient(value.at("high"), path + "/high");
    return bands;
}

AcousticMaterial ParseMaterial(const std::string& material_id, const Json& value) {
    const std::string path = "/materials/" + material_id;
    RequireCondition(
        IsAcousticMaterialId(material_id), path, "material id must match ^[a-z][a-z0-9_]{0,63}$");
    RequireClosedObject(value, path, {"absorption", "scattering", "transmission"});

    AcousticMaterial material;
    material.id = material_id;
    material.absorption = ParseThreeBands(value.at("absorption"), path + "/absorption");
    material.scattering = ParseThreeBands(value.at("scattering"), path + "/scattering");
    material.transmission = ParseThreeBands(value.at("transmission"), path + "/transmission");
    return material;
}

Json ParseUniqueKeys(std::string_view bytes) {
    if (!Persistence::SavedInputLimits::JsonDepthAllowed(bytes)) {
        Refuse("/", "JSON nesting depth exceeds shared limit");
    }
    std::vector<std::set<std::string>> active_keys;
    bool has_duplicate = false;
    auto callback = [&](int, Json::parse_event_t event, Json& value) {
        if (event == Json::parse_event_t::object_start) {
            active_keys.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            if (!active_keys.empty()) {
                const bool inserted = active_keys.back().insert(value.get<std::string>()).second;
                has_duplicate = has_duplicate || !inserted;
            }
        } else if (event == Json::parse_event_t::object_end) {
            if (!active_keys.empty()) {
                active_keys.pop_back();
            }
        }
        return true;
    };
    Json document = Json::parse(bytes.begin(), bytes.end(), callback);
    if (has_duplicate) {
        Refuse("/", "duplicate JSON key");
    }
    return document;
}

} // namespace

bool IsAcousticMaterialId(std::string_view id) {
    if (id.empty() || id.size() > 64u) {
        return false;
    }
    if (id.front() < 'a' || id.front() > 'z') {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
    });
}

AcousticMaterialTable AcousticMaterialTable::Parse(std::string_view json_bytes) {
    if (json_bytes.empty() || json_bytes.size() > kMaxAcousticMaterialBytes) {
        Refuse("/", "empty or oversized document");
    }
    if (json_bytes.find('\0') != std::string_view::npos) {
        Refuse("/", "embedded zero byte");
    }

    Json document;
    try {
        document = ParseUniqueKeys(json_bytes);
    } catch (const Json::exception& error) {
        Refuse("/", error.what());
    }

    RequireClosedObject(
        document, "/", {"schema", "bands", "default_dynamic_material", "materials"});
    RequireCondition(JsonEquals(document.at("schema"), kAcousticMaterialsSchema),
                     "/schema",
                     "unsupported schema");
    RequireCondition(
        JsonEquals(document.at("default_dynamic_material"), kDefaultDynamicBodyMaterialId),
        "/default_dynamic_material",
        "default dynamic body material must be 'dynamic_body'");

    AcousticMaterialTable table;
    table.m_band_ranges = ParseBandRanges(document.at("bands"));
    table.m_default_dynamic_material_id = std::string(kDefaultDynamicBodyMaterialId);

    const Json& materials = document.at("materials");
    RequireCondition(materials.is_object(), "/materials", "expected an object");
    RequireCondition(!materials.empty() && materials.size() <= kMaxAcousticMaterials,
                     "/materials",
                     "expected between 1 and 4096 materials");

    for (const auto& entry : materials.items()) {
        AcousticMaterial parsed = ParseMaterial(entry.key(), entry.value());
        table.m_materials.emplace(parsed.id, std::move(parsed));
    }

    for (const std::string_view required_id : kRequiredAcousticMaterialIds) {
        if (table.Find(required_id) == nullptr) {
            Refuse("/materials", "missing required material '" + std::string(required_id) + "'");
        }
    }

    return table;
}

AcousticMaterialTable AcousticMaterialTable::LoadFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        Refuse("/", "cannot open file '" + path.string() + "'");
    }

    std::string bytes;
    std::array<char, 4096> buffer{};
    while (input.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) ||
           input.gcount() > 0) {
        const auto read_count = static_cast<std::size_t>(input.gcount());
        if (bytes.size() + read_count > kMaxAcousticMaterialBytes) {
            Refuse("/", "file exceeds maximum size");
        }
        bytes.append(buffer.data(), read_count);
    }

    if (input.bad()) {
        Refuse("/", "failed reading file '" + path.string() + "'");
    }
    return Parse(bytes);
}

const AcousticMaterial* AcousticMaterialTable::Find(std::string_view id) const {
    const auto it = m_materials.find(id);
    if (it == m_materials.end()) {
        return nullptr;
    }
    return &it->second;
}

const AcousticMaterial& AcousticMaterialTable::Require(std::string_view id) const {
    const AcousticMaterial* material = Find(id);
    if (material == nullptr) {
        throw std::out_of_range("acoustic materials: unknown material '" + std::string(id) + "'");
    }
    return *material;
}

const AcousticMaterial& AcousticMaterialTable::DefaultDynamicBodyMaterial() const {
    return Require(m_default_dynamic_material_id);
}

DynamicBodyAcousticClassification
AcousticMaterialTable::ClassifyDynamicBody(const DynamicBodyAcousticDefinition& definition) const {
    if (definition.material_id) {
        const std::string& explicit_id = *definition.material_id;
        if (!explicit_id.empty()) {
            const AcousticMaterial* found = Find(explicit_id);
            if (found != nullptr) {
                return DynamicBodyAcousticClassification{
                    .material = found,
                    .used_default_fallback = false,
                };
            }
        }
    }

    return DynamicBodyAcousticClassification{
        .material = &DefaultDynamicBodyMaterial(),
        .used_default_fallback = true,
    };
}

} // namespace Luminumbra::Client::Audio
