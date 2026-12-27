#pragma once

// A ledger of the limits that a preset marked "experimental" is known to miss. The preset stays
// offered, but its misses are written down in a file next to the other worldgen fixtures, and a
// test compares every measured miss with that file. A miss that is new, worse or gone (better
// is still a change) fails the test, so nothing gets worse unseen and an improvement has to be
// recorded. Nothing here lowers a limit: the limits stay where they are.

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Luminumbra::World::Ledger {

// One missed limit: the measured value, the limit, and which side of it is allowed.
struct Reading {
    double value = 0;
    double limit = 0;
    bool upper = true; // true: the value may be at most `limit`; false: at least `limit`
};

using Readings = std::map<std::string, Reading>;

inline double Excess(const Reading& reading) {
    return reading.upper ? reading.value - reading.limit : reading.limit - reading.value;
}

[[nodiscard]] inline double Round3(double value) {
    return std::round(value * 1000.0) / 1000.0;
}

// The text for each difference between what was measured and what the ledger holds.
[[nodiscard]] inline std::vector<std::string>
Compare(const std::string& where, const Readings& now, const nlohmann::json& ledger) {
    std::vector<std::string> complaints;
    const auto object = ledger.is_object() ? ledger : nlohmann::json::object();
    for (const auto& [key, reading] : now) {
        const auto held = object.find(key);
        if (held == object.end()) {
            complaints.push_back(where + ": NEW miss " + key + ": " +
                                 std::to_string(reading.value) + " against " +
                                 (reading.upper ? "max " : "min ") + std::to_string(reading.limit) +
                                 ", not in the ledger");
            continue;
        }
        const double was = held->get<double>();
        if (std::abs(was - reading.value) < 1e-9)
            continue;
        Reading before = reading;
        before.value = was;
        complaints.push_back(
            where + ": " + (Excess(reading) > Excess(before) ? "WORSE " : "BETTER ") + key +
            ": ledger " + std::to_string(was) + ", now " + std::to_string(reading.value) +
            " against " + (reading.upper ? "max " : "min ") + std::to_string(reading.limit) +
            (Excess(reading) > Excess(before) ? "" : "; record the improvement"));
    }
    for (const auto& [key, was] : object.items()) {
        if (!now.contains(key))
            complaints.push_back(where + ": GONE " + key + " (ledger " + was.dump() +
                                 ") meets its limit now; delete the entry");
    }
    return complaints;
}

[[nodiscard]] inline nlohmann::json Record(const Readings& now) {
    auto out = nlohmann::json::object();
    for (const auto& [key, reading] : now)
        out[key] = reading.value;
    return out;
}

// True when the preset file carries "experimental": true.
[[nodiscard]] inline bool Marked(const std::filesystem::path& preset_file) {
    std::ifstream in(preset_file);
    const auto preset = nlohmann::json::parse(in, nullptr, false);
    return preset.is_object() && preset.contains("experimental") &&
           preset["experimental"].is_boolean() && preset["experimental"].get<bool>();
}

} // namespace Luminumbra::World::Ledger
