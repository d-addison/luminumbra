#include "ModeHelpers.h"
#include "../BalancedBodies.h"
#include "luminumbra_common/ai/DistantPolicy.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/world/RockSites.h"
#include "luminumbra_common/world/SceneSolids.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../ServerCliOptions.h"
#include "../ServerWorldRunner.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/network/NetworkLoopbackAuthority.h"
#include "luminumbra_common/persistence/SavedJsonAdmission.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_common/simulation/SimBudgetProfile.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/SurfaceWorkBudget.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

namespace {
std::string_view UnsupportedScheduledOption(const ServerCliOptions& options) {
    Luminumbra::world::AuthorityBootDescriptor workload;
    workload.avatar_count = static_cast<std::uint32_t>(options.avatars);
    workload.ecology_roster = options.ecology_roster;
    workload.planted_roster = options.planted_roster;
    workload.moving_anchor = options.moving;
    workload.water_smoke = options.water_smoke;
    workload.parked_bytes_limit = options.parked_bytes_limit;
    return Luminumbra::Replay::UnsupportedScheduledWorkload(workload);
}

bool ReadPresetInput(const ServerCliOptions& options,
                     const std::filesystem::path& path,
                     nlohmann::json& source) {
    namespace Persistence = Luminumbra::Persistence;
    if (options.preset_json_override) {
        const auto& bytes = *options.preset_json_override;
        if (bytes.size() > Persistence::SavedInputLimits::kPresetBytes ||
            !Persistence::SavedInputLimits::JsonDepthAllowed(bytes))
            return false;
        source = nlohmann::json::parse(bytes, nullptr, false);
        return !source.is_discarded();
    }
    bool missing = false;
    return Persistence::ReadSavedJson(
               path, Persistence::SavedInputLimits::kPresetBytes, source, missing, false) &&
           !missing;
}

// The configuration a host with these options gives its session, without a world.
bool ConfigureRuntimeSession(const ServerCliOptions& options,
                             Luminumbra::world::GameSession& session) {
    const auto root =
        options.root.empty() ? std::filesystem::path(".") : std::filesystem::path(options.root);
    std::string error;
    if (!session.RegisterComposedGame(
            root,
            options.systems_config_override ? &*options.systems_config_override : nullptr,
            error)) {
        LUMINUMBRA_CORE_ERROR("Game package refused: {}", error);
        return false;
    }
    const auto runner_config = RunnerConfigFrom(options);
    session.SetFiniteHydrologyEnabled(runner_config.finite_hydrology);
    if (runner_config.region_scheduler)
        session.SetRegionSchedulerConfig(*runner_config.region_scheduler);
    return !runner_config.weather_schedule ||
           session.SetWeatherSchedule(*runner_config.weather_schedule);
}
} // namespace

std::optional<Luminumbra::Net::BodyWireIdentity>
RuntimeBodyIdentityFrom(const ServerCliOptions& options,
                        std::optional<Luminumbra::Containers::ItemTraitsTable>& traits) {
    traits.reset();
    std::string error;
    const auto root =
        options.root.empty() ? std::filesystem::path(".") : std::filesystem::path(options.root);
    if (const auto items = luminumbra::game::ItemCatalogue::Installed(root, error)) {
        traits = items->ContainerTraits();
    } else if (!error.empty()) {
        LUMINUMBRA_CORE_ERROR("Item catalogue refused: {}", error);
        return std::nullopt;
    }
    Luminumbra::world::GameSession session;
    if (!ConfigureRuntimeSession(options, session))
        return std::nullopt;
    return Luminumbra::Server::BalancedBodyIdentity(
        session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision());
}

Luminumbra::Net::HelloMsg RuntimeHelloFrom(const ServerCliOptions& options) {
    namespace fs = std::filesystem;
    const auto root = options.root.empty() ? fs::path(".") : fs::path(options.root);
    Luminumbra::Net::HelloMsg hello;
    hello.seed = std::strtoull(options.seed.c_str(), nullptr, 10);
    hello.preset = options.preset;
    hello.client_id = LocalNetworkPlayerId(options);
    if (options.session)
        hello.protocol_version = Luminumbra::Net::kSessionDiscoveryProtocol;
    try {
        const auto solids = Luminumbra::World::InstalledSolidShapes(root);
        hello.protocol.rock_kit =
            Luminumbra::World::SolidKitDigest(Luminumbra::World::RockShapesDigest(solids.rocks),
                                              Luminumbra::World::RockShapesDigest(solids.trunks));
    } catch (const std::exception& e) {
        // Shared admission refuses the empty preset identity.
        LUMINUMBRA_CORE_ERROR("Content pack refused: {}", e.what());
        return hello;
    }
    std::string package_error;
    const auto packages =
        Luminumbra::world::ScriptPackages::Load(options.packages_path, package_error);
    if (!packages) {
        LUMINUMBRA_CORE_ERROR("Script packages refused: {}", package_error);
        return hello;
    }
    hello.protocol.packages = packages->identities();
    Luminumbra::world::GameSession session;
    if (!ConfigureRuntimeSession(options, session))
        return hello;
    // Network hosts create a new world with this calendar, even when active regions are off.
    hello.system_config_identity = session.SystemConfigIdentity(Luminumbra::world::WorldCalendar{});
    try {
        nlohmann::json source;
        if (!ReadPresetInput(
                options, root / "worlds/atlas/presets" / (options.preset + ".json"), source))
            return hello;
        std::shared_ptr<const luminumbra::ai::DistantPolicy> policy;
        const auto preset = luminumbra::ai::DistantPolicy::LoadSessionPreset(
            Luminumbra::world::ResolveEffectivePreset(
                source, Luminumbra::world::TerrainPresetUse::NewWorld),
            root / "data",
            session.ActiveRegionsEnabled(),
            policy,
            {},
            session.ContentRoots());
        hello.preset_content_hash = preset.preset_content_hash;
    } catch (const nlohmann::json::exception&) {
        // Join and soak clients have no prior world validation. Keep the empty
        // identity on parse/resolution failure so shared admission refuses it.
        return hello;
    }
    return hello;
}

Luminumbra::Server::ServerWorldRunnerConfig RunnerConfigFrom(const ServerCliOptions& options) {
    Luminumbra::Server::ServerWorldRunnerConfig config;
    config.root_path = options.root;
    config.packages_path = options.packages_path;
    config.systems_config_override = options.systems_config_override;
    config.preset_json_override = options.preset_json_override;
    config.weather_schedule = options.weather_schedule;
    config.seed = options.seed;
    config.preset = options.preset;
    config.world_id = options.world_id;
    config.surface_radius = options.surface_radius;
    config.collision_radius = options.collision_radius;
    config.test_streaming_radius_cap = options.test_streaming_radius_cap;
    config.autosave_interval_ticks = options.autosave_ticks;
    config.parked_bytes_limit = options.parked_bytes_limit;
    config.avatar_count = options.avatars;
    config.ecology_roster = options.ecology_roster;
    config.planted_roster = options.planted_roster;
    config.moving_anchor = options.moving;
    config.availability_trace = options.availability_trace;
    config.water_hash_trace = options.water_hash_trace;
    config.water_smoke = options.water_smoke;
    config.sim_budget = options.sim_budget;
    config.sim_residency =
        options.sim_budget_profile && !options.sim_budget_profile->residency_max_bytes.empty();
    config.regional_cadence_workload = options.regional_cadence_workload;
    config.regional_diagnostics = options.regional_cadence_workload;
    if (options.sim_budget_profile && options.sim_budget_profile->region_scheduler)
        config.region_scheduler =
            luminumbra::simulation::ToRegionSchedulerConfig(*options.sim_budget_profile);
    return config;
}

std::string ScheduledWorkloadRefusal(const ServerCliOptions& options) {
    if (options.weather_schedule) {
        if (const auto unsupported = UnsupportedScheduledOption(options); !unsupported.empty()) {
            return "Scheduled weather recordings cannot record " + std::string(unsupported) +
                   ": the schedule-only replay header cannot reconstruct it.";
        }
    }
    return {};
}

std::string ScheduledWorkloadRefusal(const ServerCliOptions& options,
                                     const Luminumbra::Replay::ReplayHeader& header) {
    if (Luminumbra::Replay::WeatherVersion(header.version)) {
        if (const auto unsupported = UnsupportedScheduledOption(options); !unsupported.empty()) {
            return "Cannot apply " + std::string(unsupported) +
                   ": a scheduled recording only reconstructs the default workload.";
        }
    }
    return {};
}

std::string ReplayPackageRefusal(const ServerCliOptions& options,
                                 const Luminumbra::Replay::ReplayHeader& header) {
    std::string error;
    const auto packages = Luminumbra::world::ScriptPackages::Load(options.packages_path, error);
    if (!packages)
        return "Script packages refused: " + error;
    // The game's own modules are recorded too, with the content that they loaded. They exist
    // only after the boot, which RecordedContentRefusal checks.
    auto scripts = header.packages;
    std::erase_if(scripts, [](const luminumbra::mods::PackageIdentity& package) {
        return Luminumbra::world::GameSession::IsPlayContent(package.id);
    });
    return luminumbra::mods::DescribeRecordedPackageMismatch(packages->identities(), scripts);
}

std::string RecordedContentRefusal(const Luminumbra::world::GameSession& session,
                                   const Luminumbra::Replay::ReplayHeader& header) {
    return luminumbra::mods::DescribeRecordedPackageMismatch(session.PackageIdentities(),
                                                             header.packages);
}

std::optional<Luminumbra::Server::ServerWorldRunnerConfig>
ReplayRunnerConfigFrom(const ServerCliOptions& options,
                       const Luminumbra::Replay::ReplayHeader& header,
                       Luminumbra::Replay::ConfigurationRefusal* refusal) {
    namespace fs = std::filesystem;
    using Luminumbra::world::TerrainPresetUse;
    if (refusal)
        *refusal = Luminumbra::Replay::ConfigurationRefusal::IncompatibleConfiguration;
    if (!ScheduledWorkloadRefusal(options, header).empty() ||
        !ReplayPackageRefusal(options, header).empty())
        return std::nullopt;
    // Keep the new-world 4 KiB seed bound before hashing or replacing the input.
    if (header.seed_string.size() > Luminumbra::Persistence::SavedInputLimits::kWorldSeedBytes)
        return std::nullopt;
    if (!Luminumbra::World::SurfaceRadiiSupported(header.surface_radius, header.collision_radius))
        return std::nullopt;
    Luminumbra::Server::ServerWorldRunnerConfig config;
    config.root_path = options.root;
    config.packages_path = options.packages_path;
    config.seed = header.seed_string;
    if ((header.seed >> 32) == (Luminumbra::Replay::kResolvedSeedTag >> 32)) {
        config.seed = std::to_string(static_cast<std::uint32_t>(header.seed));
    } else if (!header.seed_string.empty()) {
        // Pass decimal text into new-world creation so it cannot rehash a legacy seed.
        config.seed = std::to_string(Luminumbra::world::ResolveWorldSeed(header.seed_string, 0));
    }
    config.preset = header.preset;
    config.world_id.clear();
    config.world_name = "Replay Playback";
    config.preset_use = TerrainPresetUse::Historical;
    config.surface_radius = static_cast<int>(header.surface_radius);
    config.collision_radius = static_cast<int>(header.collision_radius);
    config.test_streaming_radius_cap = options.test_streaming_radius_cap;
    config.autosave_interval_ticks = 0;
    config.region_scheduler = RunnerConfigFrom(options).region_scheduler;
    const auto root = options.root.empty() ? fs::path(".") : fs::path(options.root);
    // Freeze the configuration used for identity admission and subsequent boot.
    Luminumbra::world::GameSession identity_session;
    std::string package_error;
    if (!identity_session.RegisterComposedGame(
            root,
            options.systems_config_override ? &*options.systems_config_override : nullptr,
            package_error)) {
        LUMINUMBRA_CORE_ERROR("Game package refused: {}", package_error);
        return std::nullopt;
    }
    config.systems_config_override = identity_session.AppliedSystemConfig();
    identity_session.SetFiniteHydrologyEnabled(config.finite_hydrology);
    if (config.region_scheduler)
        identity_session.SetRegionSchedulerConfig(*config.region_scheduler);
    if (!Luminumbra::Replay::PlaybackVersion(header.version) ||
        Luminumbra::Replay::WeatherVersion(header.version) != !header.weather_schedule.empty() ||
        ((header.version == Luminumbra::Replay::kLrec1BootVersion ||
          header.version == Luminumbra::Replay::kLrec1BootElidedVersion) !=
         header.authority_boot.has_value()))
        return std::nullopt;
    if (header.authority_boot) {
        const auto& boot = *header.authority_boot;
        std::vector<std::uint8_t> encoded;
        std::string error;
        if (header.version != Luminumbra::Replay::kLrec1BootVersion || header.tick_rate_hz != 30 ||
            header.seed != (Luminumbra::Replay::kResolvedSeedTag | boot.resolved_world_seed) ||
            (!header.seed_string.empty() &&
             Luminumbra::world::ResolveWorldSeed(header.seed_string, 1) !=
                 boot.resolved_world_seed) ||
            !Luminumbra::world::EncodeAuthorityBootDescriptor(boot, encoded, error) ||
            (options.avatars != 0 && options.avatars != static_cast<int>(boot.avatar_count)) ||
            (options.ecology_roster && !boot.ecology_roster) ||
            (options.planted_roster && !boot.planted_roster) ||
            (options.moving && !boot.moving_anchor) || (options.water_smoke && !boot.water_smoke) ||
            (options.parked_bytes_limit != config.parked_bytes_limit &&
             options.parked_bytes_limit != boot.parked_bytes_limit) ||
            boot.parked_bytes_limit > (std::numeric_limits<std::size_t>::max)()) {
            return std::nullopt;
        }
        config.finite_hydrology = boot.finite_hydrology;
        config.parked_bytes_limit = boot.parked_bytes_limit;
        config.avatar_count = static_cast<int>(boot.avatar_count);
        config.ecology_roster = boot.ecology_roster;
        config.planted_roster = boot.planted_roster;
        config.moving_anchor = boot.moving_anchor;
        config.water_smoke = boot.water_smoke;
        if (!config.region_scheduler) {
            config.region_scheduler = Luminumbra::world::RegionSchedulerConfig{
                .work_limit = boot.region_work_limit,
                .hold_ticks = boot.region_hold_ticks,
                .reduced_shift = boot.region_reduced_shift};
        }
        if (Luminumbra::Server::ServerWorldRunner::DescribeReplayBoot(config) != boot) {
            return std::nullopt;
        }
        identity_session.SetFiniteHydrologyEnabled(config.finite_hydrology);
        identity_session.SetRegionSchedulerConfig(*config.region_scheduler);
    }
    if (!header.weather_schedule.empty()) {
        Luminumbra::Systems::WeatherSchedule schedule;
        if (!Luminumbra::Systems::WeatherSchedule::Decode(header.weather_schedule, schedule) ||
            !identity_session.SetWeatherSchedule(schedule))
            return std::nullopt;
        config.weather_schedule =
            std::make_shared<const Luminumbra::Systems::WeatherSchedule>(schedule);
    }
    try {
        nlohmann::json source;
        std::filesystem::path preset_path;
        if (!options.preset_json_override) {
            const auto validation = Luminumbra::world::GameSession::ValidateWorldConfig(
                options.root, header.preset, {}, {}, identity_session.ContentRoots());
            if (!validation.ok)
                return std::nullopt;
            preset_path = validation.preset_path;
        }
        if (!ReadPresetInput(options, preset_path, source))
            return std::nullopt;
        // Exactly two supported resolutions, historical first. Never substitute
        // an arbitrary hash or rewrite an explicit selector to obtain a match.
        for (const auto use : {TerrainPresetUse::Historical, TerrainPresetUse::NewWorld}) {
            const auto resolved = Luminumbra::world::ResolveEffectivePreset(source, use);
            std::shared_ptr<const luminumbra::ai::DistantPolicy> policy;
            const auto preset = luminumbra::ai::DistantPolicy::LoadSessionPreset(
                resolved,
                root / "data",
                identity_session.ActiveRegionsEnabled(),
                policy,
                {},
                identity_session.ContentRoots());
            if (preset.ok &&
                Luminumbra::Replay::ConfigurationMatches(
                    header,
                    identity_session.SystemConfigIdentity(Luminumbra::world::WorldCalendar{}),
                    preset.preset_content_hash,
                    refusal)) {
                config.preset_json_override = resolved.dump();
                config.required_preset_content_hash = header.preset_content_hash;
                return config;
            }
        }
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
    return std::nullopt;
}

std::uint32_t ExpectedNetworkClients(const ServerCliOptions& options) {
    return options.clients > 0 ? static_cast<std::uint32_t>(options.clients) : 1u;
}

std::uint32_t LocalNetworkPlayerId(const ServerCliOptions& options) {
    return options.player_id == 0u ? 1u : options.player_id;
}

bool ResolveNetworkClientPort(const std::uint16_t base_port,
                              const std::uint32_t client_id,
                              std::uint16_t& out_port) {
    return luminumbra::network::TryNetworkMultiClientAcceptPortForClient(
        base_port, client_id, out_port);
}
