#include "../BalancedBodies.h"
#include "ModeHelpers.h"
#include "Modes.h"
#include "SmokeArtifact.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/simulation/RegionObservation.h"

namespace fs = std::filesystem;

namespace {
using Luminumbra::Server::SmokeRunResult;

// One boot + N-tick + hash + shutdown pass over a FRESH world. Smoke worlds
// are throwaway: the save directory is removed afterwards so repeated gate
// runs do not accumulate world_<timestamp> directories.
SmokeRunResult RunSmokeOnce(const ServerCliOptions& options, const char* run_label) {
    SmokeRunResult result;

    Luminumbra::Server::ServerWorldRunnerConfig config = RunnerConfigFrom(options);
    config.simulation_smoke = true;
    config.world_id.clear(); // determinism runs always boot fresh worlds
    config.world_name = std::string("Headless Smoke ") + run_label;
    if (!Luminumbra::Server::UseDurableBodies(config))
        return result;

    Luminumbra::Server::ThrowawaySaveDirGuard save_cleanup;
    Luminumbra::Server::ServerWorldRunner runner(std::move(config));
    if (!runner.Boot()) {
        return result;
    }
    save_cleanup.Arm(runner.Session()->GetWorldSaveDir());

    // gate-populated-world-replay: capture the creature count BEFORE the run so
    // the gate can assert non-vacuity (start != end => the ecology actually
    // birthed/culled creatures over the horizon, not a frozen roster).
    result.creature_count_start = runner.CreatureCount();
    auto* session = runner.Session();
    result.effective_simulation = session->EffectiveSimulationGates();
    result.effective_simulation["aether_state"] =
        session->AetherStateEnabled() && session->GetEnergyFieldState() != nullptr;
    result.effective_simulation["water_high_res"] =
        session->GetWorldSystem()->debug_water_sim_resolution() == 16;
    result.effective_simulation["finite_hydrology"] = session->FiniteHydrologyEnabled();
    result.effective_simulation["weather_rain"] = session->WeatherRainEnabled();

    result.ticks = runner.RunFixedTicks(options.ticks);
    runner.DrainAutosave(result.ticks);
    if (session->SimulationHostIntegrationEnabled() && runner.Avatars().empty() &&
        !options.regional_cadence_workload) {
        const auto& anchor = runner.SimulationSmokeAnchor();
        // A run that already stopped keeps its own reason.
        if (!result.ticks.region_fault &&
            (!anchor || result.ticks.ticks_executed == 0 ||
             session->SimulationSmokeWetRegionSeamPairs(*anchor) == 0)) {
            result.ticks.region_fault = true;
            result.ticks.region_fault_message =
                "Simulation smoke produced no wet region seam pairs";
        }
    }
    if (result.ticks.region_fault || result.ticks.ticks_executed != options.ticks) {
        LUMINUMBRA_CORE_ERROR("Smoke {}: incomplete run at tick {} of {}: {}",
                              run_label,
                              result.ticks.ticks_executed,
                              options.ticks,
                              result.ticks.region_fault_message.empty()
                                  ? "tick preparation was refused until its retries ran out"
                                  : result.ticks.region_fault_message);
        const fs::path incomplete_save_dir = runner.Session()->GetWorldSaveDir();
        runner.Shutdown(&result.shutdown_save);
        if (!incomplete_save_dir.empty()) {
            std::error_code ec;
            fs::remove_all(incomplete_save_dir, ec);
        }
        return result;
    }
    //  avatar physics telemetry — confirm the server-authoritative avatar
    // characters SETTLED on the terrain (grounded; not fallen through the world).
    if (!runner.Avatars().empty()) {
        int grounded = 0;
        for (const auto& entry : session->BodyRoster().entries()) {
            if (entry.ledger.state().support.support_id != 0)
                ++grounded;
        }
        const auto& a0 = runner.Avatars().front();
        LUMINUMBRA_CORE_INFO("Smoke {}: avatars={} grounded={} (avatar0 y={:.2f})",
                             run_label,
                             runner.Avatars().size(),
                             grounded,
                             a0.position.y);
    }
    runner.ComputeWorldHashAndSubHashes(result.world_hash, result.sub_hashes, &result.ticks.timing);
    result.scent_hash = runner.Session() ? runner.Session()->ComputeScentSubHash() : std::string();
    if (session->ActiveRegionsEnabled()) {
        if (options.sim_budget)
            result.region_ledger =
                Luminumbra::simulation::ObserveRegions(session->GetActiveRegionLedger(),
                                                       session->GetRegionSchedule(),
                                                       session->GetFieldPages());
        const auto& hashes = result.regional.emplace(Luminumbra::Server::RegionalHashes::Capture(
            *session,
            session->GetActiveRegionLedger().canonical_bytes(),
            session->GetFieldPages().canonical_bytes()));
        result.ecology_hash = session->FoldClockIntoEcologyHash(hashes.creatures);
    } else {
        result.ecology_hash = runner.ComputeEcologySubHash();
    }
    result.plant_hash = runner.Session() ? runner.Session()->ComputePlantSubHash() : std::string();
    result.creature_count_end = runner.CreatureCount();
    result.avail_trace = runner.AvailabilityTrace();   // empty unless --avail-trace
    result.water_hash_trace = runner.WaterHashTrace(); // empty unless --water-hash-trace
    if (options.sim_budget)
        result.sim_budget = runner.Session()->GetSimBudgetTelemetry();
    result.chunks_streamed = runner.StreamedChunkCount();
    result.world_id = runner.Session()->GetMetadata().worldId;
    const fs::path save_dir = runner.Session()->GetWorldSaveDir();
    runner.Shutdown(&result.shutdown_save);

    if (!save_dir.empty()) {
        std::error_code ec;
        fs::remove_all(save_dir, ec);
    }

    result.ok = !result.world_hash.empty() && result.ticks.ticks_executed == options.ticks;
    LUMINUMBRA_CORE_INFO("Smoke {}: world_hash={} ticks={} chunks={} wall={:.2f}s",
                         run_label,
                         result.world_hash,
                         result.ticks.ticks_executed,
                         result.chunks_streamed,
                         result.ticks.wall_seconds);
    return result;
}

} // namespace

int RunSmoke(const ServerCliOptions& options) try {
    LUMINUMBRA_CORE_INFO(
        "Headless server determinism smoke: preset={} seed={} ticks={} radius={}/{}",
        options.preset,
        options.seed,
        options.ticks,
        options.surface_radius,
        options.collision_radius);

    if (options.regional_cadence_pass != 0) {
        // One unchanged fresh pass. The paired verdict is not synthesized from it.
        const SmokeRunResult pass =
            RunSmokeOnce(options, options.regional_cadence_pass == 1 ? "pass-1" : "pass-2");
        if (!pass.ok) {
            return 1;
        }
        return Luminumbra::Server::WriteRegionalCadencePassArtifact(options, pass);
    }

    const SmokeRunResult first = RunSmokeOnce(options, "run-1");
    if (!first.ok) {
        return 1;
    }
    const SmokeRunResult replay = RunSmokeOnce(options, "run-2");
    if (!replay.ok) {
        return 1;
    }

    return Luminumbra::Server::WriteSmokeArtifact(options, first, replay);
} catch (const Luminumbra::Persistence::AuthorityCaptureRefused& error) {
    LUMINUMBRA_CORE_ERROR("smoke: authority hash capture refused (status={}); aborted",
                          static_cast<int>(error.status()));
    return 1;
}
