#pragma once

#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

namespace Luminumbra {

inline constexpr std::string_view kWaterScheduleHashLabel = "|waterSchedule:v1:";
inline constexpr std::string_view kWaterCursorHashLabel = "|waterSimCursor:v1:";

// The existing string slot carries either the legacy grids/cursor projection or
// the revision-selected water envelope and its labelled schedule checksum.
inline std::string_view WaterHashDifferenceSection(std::string_view a, std::string_view b) {
    const auto envelope_shape = [](std::string_view value) {
        if (value.size() != 32 + kWaterScheduleHashLabel.size() ||
            value.substr(16, kWaterScheduleHashLabel.size()) != kWaterScheduleHashLabel) {
            return false;
        }
        for (const auto digits :
             {value.substr(0, 16), value.substr(16 + kWaterScheduleHashLabel.size())}) {
            for (const char digit : digits) {
                if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'))) {
                    return false;
                }
            }
        }
        return true;
    };
    if (envelope_shape(a) && envelope_shape(b)) {
        return a.substr(0, 16) == b.substr(0, 16) &&
                       a.substr(16 + kWaterScheduleHashLabel.size()) !=
                           b.substr(16 + kWaterScheduleHashLabel.size())
                   ? "water/schedule"
                   : "water";
    }
    const auto known_shape = [](std::string_view value) {
        return value.size() == 16 ||
               (value.size() == 32 + kWaterCursorHashLabel.size() &&
                value.substr(16, kWaterCursorHashLabel.size()) == kWaterCursorHashLabel);
    };
    if (known_shape(a) && known_shape(b) && a != b && a.substr(0, 16) == b.substr(0, 16))
        return "water/cursor";
    return "water";
}

// Shared immutable value for network and replay checkpoints. Mesh is derived
// state; only world, terrain, water and entity hashes participate in the oracle.
struct HashCheckpoint {
    std::uint64_t tick = 0;
    std::string world_hash;
    std::string terrain;
    std::string water;
    std::string entities;
};

} // namespace Luminumbra
