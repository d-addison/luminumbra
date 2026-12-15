#pragma once

// Narrow, game-neutral view of a running session for the storm quit/reload evidence
// capture (client scenario harness and the headless continuity test).
//
// The capture module is engine-side and must not include the game-owned GameSession
// header. It consumes this interface instead; GameSession.cpp, which already owns the
// session, defines the factories below. Every accessor forwards one existing
// GameSession member unchanged.

#include "../fields/FieldPageState.h"
#include "../systems/WeatherSystem.h"
#include "ActiveRegionLedger.h"
#include "WorldMetadata.h"
#include "luminumbra/core/Types.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace Luminumbra::world {

class GameSession;

class StormReloadAccess {
public:
    virtual ~StormReloadAccess() = default;

    [[nodiscard]] virtual const std::string& WorldOpenError() const = 0;
    [[nodiscard]] virtual const FieldPageState& Fields() const = 0;
    [[nodiscard]] virtual const WorldMetadata& Metadata() const = 0;
    [[nodiscard]] virtual const Vec3& AmbientAnchor() const = 0;
    [[nodiscard]] virtual std::uint64_t SimulationTickCount() const = 0;
    [[nodiscard]] virtual const std::string& PresetContentHash() const = 0;
    [[nodiscard]] virtual std::string SystemConfigIdentity() const = 0;

    [[nodiscard]] virtual Vec2 SampleGroundWind(const Vec3& position) const = 0;
    [[nodiscard]] virtual Systems::WeatherSample SampleWeather(const Vec3& position) const = 0;
    [[nodiscard]] virtual float SampleAether(const Vec3& position) const = 0;

    [[nodiscard]] virtual std::string RegionalWindSubHash() const = 0;
    [[nodiscard]] virtual std::string RegionalWeatherSubHash() const = 0;
    [[nodiscard]] virtual std::string RegionalAetherSubHash() const = 0;
    [[nodiscard]] virtual std::string AetherStateSubHash() const = 0;
    // Empty when the session has no weather system.
    [[nodiscard]] virtual std::string WeatherSystemSubHash() const = 0;

    // Mutators. A view made from a const session refuses both.
    //
    // The session deliberately exposes no storm clock mutator. The headless session
    // tests prime the same way: the field state is a non-const member of a non-const
    // session, and only scenario/test code writes it.
    [[nodiscard]] virtual bool SetWeatherAge(RegionKey owner, std::uint64_t active_age) = 0;
    // Synchronous full-snapshot save on the host thread, like the quit save. True only
    // when the save call and its report both say it was saved.
    [[nodiscard]] virtual bool SaveFullSnapshotTo(const std::filesystem::path& save_dir) = 0;
};

[[nodiscard]] std::unique_ptr<StormReloadAccess> MakeStormReloadAccess(const GameSession& session);
[[nodiscard]] std::unique_ptr<StormReloadAccess> MakeStormReloadAccess(GameSession& session);

} // namespace Luminumbra::world
