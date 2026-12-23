#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace Luminumbra {

inline constexpr std::string_view kWaterScheduleHashLabel = "|waterSchedule:v1:";
inline constexpr std::string_view kWaterCursorHashLabel = "|waterSimCursor:v1:";

// The existing string slot carries either the legacy grids/cursor projection or
// the revision-selected water envelope and its labelled schedule checksum.
inline std::string_view WaterHashDifferenceSection(std::string_view a, std::string_view b) {
    if (a == b || a.substr(0, 16) != b.substr(0, 16))
        return "water";
    const auto checksum = [](std::string_view value) {
        return value.size() == 16 &&
               value.find_first_not_of("0123456789abcdef") == std::string_view::npos;
    };
    const auto labelled = [&](std::string_view value, std::string_view label) {
        return value.size() == 32 + label.size() && value.substr(16, label.size()) == label &&
               checksum(value.substr(0, 16)) && checksum(value.substr(16 + label.size()));
    };
    if (labelled(a, kWaterScheduleHashLabel) && labelled(b, kWaterScheduleHashLabel))
        return "water/schedule";
    const auto cursor = [&](std::string_view value) {
        return checksum(value) || labelled(value, kWaterCursorHashLabel);
    };
    return cursor(a) && cursor(b) ? "water/cursor" : "water";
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
