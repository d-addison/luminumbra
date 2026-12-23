#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <variant>

namespace Luminumbra {

// One resolved config:v1 snapshot. Hosts supply stable schema ordinals and
// resolve defaults before registration. Disabled and excluded slots stay reserved.
class ConfigRegistry {
public:
    static constexpr std::size_t kMaxKeys = 32;
    static constexpr std::size_t kMaxParams = 64;

    enum class Residency {
        Hashed,
        Excluded
    };
    struct Key {
        std::size_t position;
        std::string name;
        Residency residency;
        bool enabled;
    };
    using Vector = std::array<float, 3>;
    struct Param {
        std::size_t position;
        std::size_t owner;
        std::string name;
        std::variant<float, Vector> value;
    };
    // Inclusive bounds for a scalar or for every vector component. An empty unit
    // means dimensionless; otherwise use at most 32 printable ASCII bytes, no spaces.
    struct ParamRange {
        float minimum;
        float maximum;
        std::string unit;
    };

    // Register the owner before its params. Key and param positions are separate
    // global spaces. Names are unique per residency for keys and per owner for
    // params. Invalid names, missing owners and collisions leave the snapshot intact.
    [[nodiscard]] bool RegisterKey(const Key& key);
    [[nodiscard]] bool RegisterParam(const Param& param);
    // Also refuse non-finite or reversed bounds, an invalid unit, and any value
    // that is NaN or outside the bounds. Values are never clamped.
    [[nodiscard]] bool RegisterParam(const Param& param, const ParamRange& range);
    // The declared range, or empty for an unregistered or unranged position.
    // Ranges and units are validation metadata and never enter canonical bytes.
    [[nodiscard]] std::optional<ParamRange> FindParamRange(std::size_t position) const;

    // In increasing key position, then increasing param position within each key.
    // No enabled hashed keys yields an empty string, including no domain prefix.
    [[nodiscard]] std::string SerializeCanonical() const;
    [[nodiscard]] std::string ComputeSubHash() const;

private:
    std::map<std::size_t, Key> m_keys;
    std::map<std::size_t, Param> m_params;
    std::map<std::size_t, ParamRange> m_ranges;
};

} // namespace Luminumbra
