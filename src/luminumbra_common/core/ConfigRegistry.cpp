#include "ConfigRegistry.h"

#include "CanonicalStateHash.h"
#include "PhaseScheduler.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string_view>

namespace Luminumbra {
namespace {
bool ValidConfigName(std::string_view name) {
    // Reserve the config:v1 field separators, including the enabled marker.
    return IsScheduleIdentifier(name) && name.find(':') == std::string_view::npos;
}

bool ValidRange(const ConfigRegistry::ParamRange& range) {
    return std::isfinite(range.minimum) && std::isfinite(range.maximum) &&
           range.minimum <= range.maximum && range.unit.size() <= 32 &&
           std::all_of(range.unit.begin(), range.unit.end(), [](unsigned char byte) {
               return byte > 0x20 && byte < 0x7f;
           });
}

bool WithinRange(const std::variant<float, ConfigRegistry::Vector>& value,
                 const ConfigRegistry::ParamRange& range) {
    // Both comparisons are false for NaN, so it is always refused.
    const auto within = [&](float component) {
        return component >= range.minimum && component <= range.maximum;
    };
    if (const auto* vector = std::get_if<ConfigRegistry::Vector>(&value)) {
        return std::all_of(vector->begin(), vector->end(), within);
    }
    return within(std::get<float>(value));
}
} // namespace

bool ConfigRegistry::RegisterKey(const Key& key) {
    if (key.position >= kMaxKeys || !ValidConfigName(key.name) ||
        (key.residency != Residency::Hashed && key.residency != Residency::Excluded) ||
        std::any_of(m_keys.begin(), m_keys.end(), [&](const auto& entry) {
            return entry.second.residency == key.residency && entry.second.name == key.name;
        })) {
        return false;
    }
    return m_keys.emplace(key.position, key).second;
}

bool ConfigRegistry::RegisterParam(const Param& param) {
    if (param.position >= kMaxParams || !ValidConfigName(param.name) ||
        !m_keys.contains(param.owner) ||
        std::any_of(m_params.begin(), m_params.end(), [&](const auto& entry) {
            return entry.second.owner == param.owner && entry.second.name == param.name;
        })) {
        return false;
    }
    return m_params.emplace(param.position, param).second;
}

bool ConfigRegistry::RegisterParam(const Param& param, const ParamRange& range) {
    if (!ValidRange(range) || !WithinRange(param.value, range) || !RegisterParam(param)) {
        return false;
    }
    m_ranges.emplace(param.position, range);
    return true;
}

std::optional<ConfigRegistry::ParamRange>
ConfigRegistry::FindParamRange(std::size_t position) const {
    const auto found = m_ranges.find(position);
    return found == m_ranges.end() ? std::nullopt : std::optional(found->second);
}

std::string ConfigRegistry::SerializeCanonical() const {
    std::ostringstream bytes;
    bytes.imbue(std::locale::classic());
    bytes << std::setprecision(17);
    bool any = false;
    for (const auto& [position, key] : m_keys) {
        if (key.residency != Residency::Hashed || !key.enabled) {
            continue;
        }
        if (!any) {
            bytes << "config:v1:";
            any = true;
        }
        bytes << key.name << ":en=1;";
        for (const auto& entry : m_params) {
            const auto& param = entry.second;
            if (param.owner != position) {
                continue;
            }
            bytes << param.name << '=';
            if (const auto* vector = std::get_if<Vector>(&param.value)) {
                const auto& [x, y, z] = *vector;
                bytes << x << ',' << y << ',' << z;
            } else {
                bytes << std::get<float>(param.value);
            }
            bytes << ';';
        }
    }
    return bytes.str();
}

std::string ConfigRegistry::ComputeSubHash() const {
    return Core::CanonicalStateHash(SerializeCanonical());
}
} // namespace Luminumbra
