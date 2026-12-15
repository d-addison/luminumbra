#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::ScenarioHarness {

struct FarLodHorizonStation {
    std::string name;
    double yaw_degrees = 0;
    double pitch_degrees = 0;
    float eye_height_meters = 1.8f; // spawn-relative fixed stations only
    std::string kind = "fixed";
    std::optional<std::array<double, 3>> position{};
};

// Sweep is the fraction of the far-enabled phase elapsed, in [0, 1].
// Never advance past the first station without a paired capture.
std::size_t FarHorizonSweepIndex(double sweep, const std::vector<bool>& written);

// A manifest adds absolute discovery poses after the five spawn-relative controls.
// Its world identity is checked against the live session before moving the camera.
std::vector<FarLodHorizonStation> BuildFarLodHorizonStations(std::istream* manifest = nullptr,
                                                             std::string_view preset = {},
                                                             std::uint32_t seed = 0);

} // namespace Luminumbra::Client::ScenarioHarness
