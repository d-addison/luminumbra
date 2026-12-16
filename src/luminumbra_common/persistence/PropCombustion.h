#pragma once

#include "../components/CombustionComponents.h"

#include <bit>
#include <concepts>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace Luminumbra::Persistence {

// Versioned component payload inside the owning prop record. The enclosing
// record owns identity, transform, generation and authority package digest.
inline constexpr std::uint16_t kPropCombustionVersion = 1;
struct PropCombustionRecord {
    Components::CombustibleComponent fuel;
    Components::PropCombustionComponent prop;
};

inline std::string EncodePropCombustion(const Components::CombustibleComponent& fuel,
                                        const Components::PropCombustionComponent& prop,
                                        const Components::BurnMaterials& materials) {
    const auto* row = materials.Resolve(prop.material_id);
    if (!row || !ValidPropFire(fuel, prop, *row))
        throw std::invalid_argument("Invalid prop combustion record");
    std::string bytes;
    const auto put = [&bytes]<std::unsigned_integral T>(T value) {
        for (std::size_t i = 0; i < sizeof(T); ++i)
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 255u));
    };
    put(kPropCombustionVersion);
    put(static_cast<std::uint8_t>(prop.material_id.size()));
    bytes += prop.material_id;
    put(static_cast<std::uint8_t>(prop.ignition_permitted));
    put(fuel.fuel_milli);
    put(fuel.moisture_milli);
    put(fuel.burn_state);
    put(fuel.burn_ticks_remaining);
    put(std::bit_cast<std::uint32_t>(fuel.ignition_radius));
    put(prop.heat_milli);
    put(prop.char_milli);
    put(prop.ember_ticks_remaining);
    put(prop.ignition_source);
    put(prop.transition);
    return bytes;
}

inline std::optional<PropCombustionRecord>
DecodePropCombustion(std::string_view bytes, const Components::BurnMaterials& materials) {
    PropCombustionRecord result;
    auto& [fuel, prop] = result;
    const auto get = [&bytes]<std::unsigned_integral T>(T& value) {
        if (bytes.size() < sizeof(T))
            return false;
        std::uint64_t bits = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            bits |= std::uint64_t{static_cast<unsigned char>(bytes[i])} << (8 * i);
        value = static_cast<T>(bits);
        bytes.remove_prefix(sizeof(T));
        return true;
    };
    std::uint16_t version{};
    std::uint8_t length{}, permitted{};
    std::uint32_t radius{};
    if (!get(version) || version != kPropCombustionVersion || !get(length) || length > 64 ||
        length > bytes.size())
        return std::nullopt;
    prop.material_id = bytes.substr(0, length);
    bytes.remove_prefix(length);
    if (!get(permitted) || permitted > 1 || !get(fuel.fuel_milli) || !get(fuel.moisture_milli) ||
        !get(fuel.burn_state) || !get(fuel.burn_ticks_remaining) || !get(radius) ||
        !get(prop.heat_milli) || !get(prop.char_milli) || !get(prop.ember_ticks_remaining) ||
        !get(prop.ignition_source) || !get(prop.transition) || !bytes.empty())
        return std::nullopt;
    prop.ignition_permitted = permitted != 0;
    fuel.ignition_radius = std::bit_cast<float>(radius);
    const auto* row = materials.Resolve(prop.material_id);
    if (!row || !ValidPropFire(fuel, prop, *row))
        return std::nullopt;
    return result;
}

} // namespace Luminumbra::Persistence
