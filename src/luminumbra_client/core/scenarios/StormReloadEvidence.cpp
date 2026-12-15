#include "StormReloadEvidence.h"

#include "luminumbra/core/Types.h"
#include "luminumbra_common/fields/FieldPageState.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"
#include "luminumbra_common/world/ActiveRegionLedger.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/WorldClock.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iomanip>
#include <set>
#include <system_error>

namespace Luminumbra::Client::ScenarioHarness::StormReload {

namespace {

using Luminumbra::world::FieldPageState;
using Luminumbra::world::GameSession;
using Luminumbra::world::RegionKey;

// Binary32 field with its exact bit pattern. The validator compares bits exactly and
// tolerates only decoded drift, so both views are recorded.
nlohmann::json FloatBits(std::uint32_t bits) {
    return {{"bits", bits}, {"value", static_cast<double>(std::bit_cast<float>(bits))}};
}

nlohmann::json OwnerJson(RegionKey owner) {
    return nlohmann::json::array({owner.x, owner.z});
}

nlohmann::json Vec2Json(const Luminumbra::Vec2& value) {
    return nlohmann::json::array({static_cast<double>(value.x), static_cast<double>(value.y)});
}

nlohmann::json ProbeJson(const GameSession& session, float x, float z) {
    const Luminumbra::Vec3 position(x, kProbeHeight, z);
    const auto weather = session.SampleRegionalWeather(position);
    return {
        {"position",
         nlohmann::json::array({static_cast<double>(position.x),
                                static_cast<double>(position.y),
                                static_cast<double>(position.z)})},
        {"wind",
         Vec2Json(session.SampleRegionalWind(position, Luminumbra::Systems::WindLayer::Ground))},
        {"weather",
         {{"category", static_cast<unsigned>(weather.category)},
          {"precip_intensity", static_cast<double>(weather.precip_intensity)},
          {"storm_intensity", static_cast<double>(weather.storm_intensity)},
          {"wind", Vec2Json(weather.wind)}}},
        {"aether", static_cast<double>(session.SampleRegionalAether(position))}};
}

// Owners whose stored bytes can differ across a reload: the owner of every corner cell
// of every resident page, and every owner with a weather clock.
std::set<RegionKey> CapturedOwners(const FieldPageState& fields) {
    std::set<RegionKey> owners;
    for (const auto& [key, page] : fields.pages()) {
        (void)page;
        const std::int32_t x = key.x * FieldPageState::kPageCells;
        const std::int32_t z = key.z * FieldPageState::kPageCells;
        constexpr std::int32_t last = FieldPageState::kPageCells - 1;
        for (const auto [dx, dz] :
             {std::pair<std::int32_t, std::int32_t>{0, 0}, {last, 0}, {0, last}, {last, last}}) {
            owners.insert(FieldPageState::region_of_cell(x + dx, z + dz));
        }
    }
    for (const auto& [owner, weather] : fields.weather_owners()) {
        (void)weather;
        owners.insert(owner);
    }
    return owners;
}

std::string FileNameOf(const std::filesystem::path& directory) {
    auto name = directory.filename();
    if (name.empty() && directory.has_parent_path()) {
        name = directory.parent_path().filename();
    }
    return name.generic_string();
}

nlohmann::json Artifact(const char* phase,
                        const std::filesystem::path& session_dir,
                        const std::string& timestamp) {
    return {{"schema", kSchema},
            {"phase", phase},
            {"passed", false},
            {"failure_reason", ""},
            {"timestamp_utc", timestamp},
            {"session_dir_name", FileNameOf(session_dir)},
            {"resume_ticks", kResumeTicks},
            {"captures", nlohmann::json::object()},
            {"tolerances", Tolerances()}};
}

PhaseResult Fail(PhaseResult& result, std::string reason) {
    result.passed = false;
    result.failure_reason = reason;
    result.artifact["passed"] = false;
    result.artifact["failure_reason"] = std::move(reason);
    return result;
}

bool TickMany(const TickFn& tick, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!tick()) {
            return false;
        }
    }
    return true;
}

bool EveryStormActive(const GameSession& session, std::uint32_t minimum_age) {
    const auto& storms = session.GetFieldPages().storms();
    if (storms.empty()) {
        return false;
    }
    for (const auto& storm : storms) {
        if (storm.active_age < minimum_age) {
            return false;
        }
    }
    return true;
}

} // namespace

nlohmann::json Tolerances() {
    // Mirrors TOLERANCES in tools/perf/storm_reload_evidence.py.
    return {{"position", 0.05},
            {"velocity", 1e-6},
            {"intensity", 1e-7},
            {"wind", 1e-5},
            {"weather", 1e-6},
            {"aether", 1e-6}};
}

std::pair<std::int32_t, std::int32_t> AnchorOwner(const GameSession& session) {
    const auto& anchor = session.GetAmbientFieldAnchor();
    return {static_cast<std::int32_t>(std::floor(static_cast<double>(anchor.x) / 512.0)),
            static_cast<std::int32_t>(std::floor(static_cast<double>(anchor.z) / 512.0))};
}

bool PrimeStormEpoch(GameSession& session,
                     std::int32_t owner_x,
                     std::int32_t owner_z,
                     std::uint64_t epoch) {
    constexpr auto period = FieldPageState::kStormSpawnEpochTicks;
    if (epoch == 0 || epoch > (Luminumbra::world::WorldClock::kTickLimit - 1) / period) {
        return false;
    }
    // The session deliberately exposes no storm clock mutator. The headless session
    // tests prime the same way: the field state is a non-const member of this
    // non-const session, and only this scenario/test code writes it.
    return const_cast<FieldPageState&>(session.GetFieldPages())
        .set_weather_age(RegionKey{owner_x, owner_z}, epoch * period - 1);
}

nlohmann::json CaptureSnapshot(const GameSession& session) {
    const auto& fields = session.GetFieldPages();
    const auto& metadata = session.GetMetadata();
    const auto& anchor = session.GetAmbientFieldAnchor();
    const auto [owner_x, owner_z] = AnchorOwner(session);

    nlohmann::json storms = nlohmann::json::array();
    for (const auto& storm : fields.storms()) {
        storms.push_back({{"owner", OwnerJson(storm.owner)},
                          {"spawn_tick", storm.spawn_tick},
                          {"seed_salt", storm.seed_salt},
                          {"lifetime_ticks", storm.lifetime_ticks},
                          {"active_age", storm.active_age},
                          {"center_x", FloatBits(storm.center_x)},
                          {"center_z", FloatBits(storm.center_z)},
                          {"velocity_x", FloatBits(storm.velocity_x)},
                          {"velocity_z", FloatBits(storm.velocity_z)},
                          {"intensity", FloatBits(storm.intensity)}});
    }
    nlohmann::json strikes = nlohmann::json::array();
    for (const auto& strike : fields.strikes()) {
        strikes.push_back({{"owner", OwnerJson(strike.owner)},
                           {"strike_tick", strike.strike_tick},
                           {"world_x", FloatBits(strike.world_x)},
                           {"world_z", FloatBits(strike.world_z)},
                           {"magnitude", FloatBits(strike.magnitude)},
                           {"storm_salt", strike.storm_salt},
                           {"active_age", strike.active_age}});
    }
    nlohmann::json owner_digests = nlohmann::json::array();
    for (const RegionKey owner : CapturedOwners(fields)) {
        owner_digests.push_back(
            {{"owner", OwnerJson(owner)},
             {"digest", Luminumbra::Persistence::StableChecksum(fields.region_bytes(owner))}});
    }

    // One probe at each storm centre, then four fixed probes around the anchor.
    nlohmann::json probes = nlohmann::json::array();
    for (const auto& storm : fields.storms()) {
        probes.push_back(ProbeJson(
            session, std::bit_cast<float>(storm.center_x), std::bit_cast<float>(storm.center_z)));
    }
    for (const auto [dx, dz] : {std::pair<float, float>{0.0f, 0.0f},
                                {kProbeSpacing, 0.0f},
                                {0.0f, kProbeSpacing},
                                {-kProbeSpacing, -kProbeSpacing}}) {
        probes.push_back(ProbeJson(session, anchor.x + dx, anchor.z + dz));
    }

    const auto* weather_system = session.GetWeatherSystem();
    return {{"simulation_tick", session.GetSimulationTickCount()},
            {"world_seed", metadata.seed},
            {"world_type", metadata.worldType},
            {"world_id", metadata.worldId},
            {"world_identity",
             {{"preset_content_hash", session.PresetContentHash()},
              {"system_config_identity", session.SystemConfigIdentity()},
              {"resolved_seed", metadata.resolvedSeed},
              {"seed_conversion_version", metadata.seedConversionVersion}}},
            {"ambient_anchor",
             {{"position",
               nlohmann::json::array({static_cast<double>(anchor.x),
                                      static_cast<double>(anchor.y),
                                      static_cast<double>(anchor.z)})},
              {"owner", nlohmann::json::array({owner_x, owner_z})}}},
            {"storms", std::move(storms)},
            {"strikes", std::move(strikes)},
            {"page_count", fields.page_count()},
            {"fields_digest", Luminumbra::Persistence::StableChecksum(fields.serialize())},
            {"owner_digests", std::move(owner_digests)},
            {"subhashes",
             {{"regional_wind", session.ComputeRegionalWindSubHash()},
              {"regional_weather", session.ComputeRegionalWeatherSubHash()},
              {"regional_aether", session.ComputeRegionalAetherSubHash()},
              {"aether_state", session.ComputeAetherStateSubHash()},
              {"weather_system",
               weather_system ? weather_system->ComputeWeatherSubHash() : std::string()}}},
            {"probes", std::move(probes)}};
}

PhaseResult RunSavePhase(GameSession& session,
                         const std::filesystem::path& session_dir,
                         const TickFn& tick,
                         const std::string& timestamp_utc) {
    PhaseResult result;
    result.artifact = Artifact("save", session_dir, timestamp_utc);
    if (session_dir.empty()) {
        return Fail(result, "session_dir_missing");
    }
    if (!session.GetWorldOpenError().empty()) {
        return Fail(result, session.GetWorldOpenError());
    }

    // Enter a storm: try successive spawn epochs until a deterministic draw succeeds.
    const auto [owner_x, owner_z] = AnchorOwner(session);
    std::uint32_t ticks_spent = 0;
    for (std::uint64_t epoch = kFirstStormEpoch;
         epoch <= kLastStormEpoch && session.GetFieldPages().storms().empty();
         ++epoch) {
        if (!PrimeStormEpoch(session, owner_x, owner_z, epoch)) {
            return Fail(result, "storm_epoch_prime_refused");
        }
        if (!tick()) {
            return Fail(result, "tick_refused");
        }
        ++ticks_spent;
    }
    if (session.GetFieldPages().storms().empty()) {
        return Fail(result, "storm_not_born");
    }
    while (!EveryStormActive(session, kSaveActiveAge)) {
        if (ticks_spent >= kMaxSaveTicks) {
            return Fail(result, "storm_never_active");
        }
        if (!tick()) {
            return Fail(result, "tick_refused");
        }
        ++ticks_spent;
    }

    result.artifact["captures"]["at_save"] = CaptureSnapshot(session);

    Luminumbra::world::WorldStateSaveReport report;
    // Synchronous on the host thread, like the quit save.
    if (!session.SaveWorldStateTo(session_dir, &report, /*full_snapshot=*/true) || !report.saved) {
        return Fail(result, "world_state_save_failed");
    }

    if (!TickMany(tick, kResumeTicks)) {
        return Fail(result, "tick_refused");
    }
    result.artifact["captures"]["after_continuation"] = CaptureSnapshot(session);
    result.artifact["passed"] = true;
    result.passed = true;
    return result;
}

PhaseResult RunLoadPhase(GameSession& session,
                         const std::filesystem::path& session_dir,
                         const TickFn& tick,
                         const std::string& timestamp_utc) {
    PhaseResult result;
    result.artifact = Artifact("load", session_dir, timestamp_utc);
    if (session_dir.empty()) {
        return Fail(result, "session_dir_missing");
    }
    if (!session.GetWorldOpenError().empty()) {
        return Fail(result, session.GetWorldOpenError());
    }

    // Capture before anything advances the restored simulation.
    result.artifact["captures"]["at_load"] = CaptureSnapshot(session);
    if (!TickMany(tick, kResumeTicks)) {
        return Fail(result, "tick_refused");
    }
    result.artifact["captures"]["after_resume"] = CaptureSnapshot(session);
    result.artifact["passed"] = true;
    result.passed = true;
    return result;
}

bool WriteArtifact(const std::filesystem::path& artifact_dir,
                   const char* file_name,
                   const nlohmann::json& artifact) {
    std::error_code ec;
    std::filesystem::create_directories(artifact_dir, ec);
    std::ofstream output(artifact_dir / file_name);
    output << std::setw(2) << artifact << '\n';
    return output.good();
}

} // namespace Luminumbra::Client::ScenarioHarness::StormReload
