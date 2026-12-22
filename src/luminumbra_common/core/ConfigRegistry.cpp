#include "ConfigRegistry.h"

#include "CanonicalStateHash.h"
#include "PhaseScheduler.h"

#include <algorithm>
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
