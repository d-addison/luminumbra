#pragma once

// What a regional owner supplies to the wind, weather and aether systems when it
// replaces their single global grids. The owner keeps region admission, hashing
// and its calendar; the systems only sample through this interface.

#include "../../../include/luminumbra/core/Types.h"

#include <string>

namespace Luminumbra::world {
class WorldClock;
}

namespace Luminumbra::Systems {

struct WeatherSample;
enum class WindLayer : int;

class RegionalFieldSource {
public:
    virtual ~RegionalFieldSource() = default;

    [[nodiscard]] virtual const world::WorldClock& GetWorldClock() const = 0;
    [[nodiscard]] virtual Vec2 SampleRegionalWind(const Vec3& position, WindLayer layer) const = 0;
    [[nodiscard]] virtual WeatherSample SampleRegionalWeather(const Vec3& position) const = 0;
    [[nodiscard]] virtual float SampleRegionalAether(const Vec3& position) const = 0;
    [[nodiscard]] virtual std::string ComputeRegionalWindSubHash() const = 0;
    [[nodiscard]] virtual std::string ComputeRegionalWeatherSubHash() const = 0;
    [[nodiscard]] virtual std::string ComputeRegionalAetherSubHash() const = 0;
};

} // namespace Luminumbra::Systems
