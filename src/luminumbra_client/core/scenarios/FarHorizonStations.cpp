#include "core/scenarios/FarHorizonStations.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::ScenarioHarness {
namespace {
using nlohmann::json;

json ReadManifest(std::istream& input) {
    std::string bytes(65537, '\0');
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!input.eof() || input.bad() || input.gcount() <= 0) {
        throw std::runtime_error("Missing, unreadable or oversized station manifest");
    }
    bytes.resize(static_cast<std::size_t>(input.gcount()));
    std::vector<std::set<std::string>> keys;
    return json::parse(bytes, [&keys](int depth, json::parse_event_t event, json& value) {
        if (depth > 8) {
            throw std::runtime_error("Station manifest nesting exceeds limit");
        }
        if (event == json::parse_event_t::object_start) {
            keys.emplace_back();
        } else if (event == json::parse_event_t::key) {
            if (!keys.back().insert(value.get<std::string>()).second) {
                throw std::runtime_error("Duplicate station manifest field");
            }
        } else if (event == json::parse_event_t::object_end) {
            keys.pop_back();
        }
        return true;
    });
}

double PoseNumber(const json& pose, const char* key) {
    const auto& field = pose.at(key);
    if (!field.is_number()) {
        throw std::runtime_error("Station pose requires numeric fields");
    }
    const double value = field.get<double>();
    if (!std::isfinite(value) || std::abs(value) > 8388608 ||
        std::abs(static_cast<double>(static_cast<float>(value)) - value) > 0.05) {
        throw std::runtime_error("Station pose outside camera domain or precision");
    }
    return value;
}
} // namespace

std::size_t FarHorizonSweepIndex(double sweep, const std::vector<bool>& written) {
    const auto count = written.size();
    if (count == 0)
        throw std::invalid_argument("Empty far horizon sweep");
    // The fixed sweep reaches its fifth view at 4/5 of phase B. Preserve
    // that last window for the final view even with additional stations.
    constexpr double last_start = 4.0 / 5.0;
    const auto scheduled =
        sweep >= last_start
            ? count - 1
            : static_cast<std::size_t>(sweep * (static_cast<double>(count - 1) / last_start));
    const auto pending = std::find(written.begin(), written.end(), false);
    return std::min(scheduled, static_cast<std::size_t>(pending - written.begin()));
}

std::vector<FarLodHorizonStation>
BuildFarLodHorizonStations(std::istream* manifest, std::string_view preset, std::uint32_t seed) {
    std::vector<FarLodHorizonStation> result{
        {"eye_yaw_000", 0, 0, 1.8f},
        {"eye_yaw_090", 90, 0, 1.8f},
        {"eye_yaw_180", 180, 0, 1.8f},
        {"eye_yaw_270", 270, 0, 1.8f},
        {"elevated", 45, -20, 80.0f},
    };
    if (!manifest) {
        return result;
    }
    const auto document = ReadManifest(*manifest);
    if (document.size() != 4 || document.at("schema") != "luminumbra.farlod_stations.v1" ||
        preset.empty() || document.at("world_preset") != json(preset) || seed > 2147483615 ||
        !document.at("seed").is_number_unsigned() || document.at("seed") != seed) {
        throw std::runtime_error("Station manifest schema or world mismatch");
    }
    const auto& stations = document.at("stations");
    if (!stations.is_array() || stations.empty() || stations.size() > 64) {
        throw std::runtime_error("Station manifest requires 1 to 64 additional stations");
    }
    constexpr std::array<std::string_view, 6> kinds{
        "mouth", "arch", "deep-interior", "coverage", "horizon", "horizon-16km"};
    for (const auto& row : stations) {
        const auto name = row.at("name").get<std::string>();
        const auto kind = row.at("kind").get<std::string>();
        // Names are also used in screenshot paths on case-insensitive filesystems.
        if (row.size() != 3 || name.empty() || name.size() > 96 || name.front() == '-' ||
            name.front() == '_' ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos ||
            std::any_of(result.begin(),
                        result.end(),
                        [&](const auto& station) { return station.name == name; }) ||
            std::find(kinds.begin(), kinds.end(), kind) == kinds.end()) {
            throw std::runtime_error("Invalid or duplicate station name or kind");
        }
        const auto& pose = row.at("pose");
        const double yaw = PoseNumber(pose, "yaw");
        const double pitch = PoseNumber(pose, "pitch");
        if (pose.size() != 5 || yaw < -180 || yaw >= 180 || std::abs(pitch) > 89 ||
            (kind == "horizon-16km" && (yaw != 0 || pitch != 0))) {
            throw std::runtime_error("Invalid station pose");
        }
        result.push_back(
            {name,
             yaw,
             pitch,
             0,
             kind,
             std::array{PoseNumber(pose, "x"), PoseNumber(pose, "y"), PoseNumber(pose, "z")}});
    }
    return result;
}

} // namespace Luminumbra::Client::ScenarioHarness
