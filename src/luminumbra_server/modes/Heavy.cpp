#include "../BalancedBodies.h"
#include "../HeavyComparison.h"
#include "JsonArtifact.h"
#include "ModeHelpers.h"
#include "Modes.h"
#include "luminumbra_common/HashCheckpoint.h"
#include "luminumbra_common/persistence/WorldSaveService.h"

#include <optional>
#include <stdexcept>

using Luminumbra::Server::AuthoritativeStateEqual;
using Luminumbra::Server::CaptureGroundObjects;
using Luminumbra::Server::CaptureScentBits;
using Luminumbra::Server::FieldPageDifference;
using Luminumbra::Server::GroundObjectDifference;
using Luminumbra::Server::HeavyHashes;
using Luminumbra::Server::HeavyOwnerCapture;
using Luminumbra::Server::HeavyOwnerDifference;
using Luminumbra::Server::MeshEqual;
using Luminumbra::Server::SavedStateEqual;
using Luminumbra::Server::ScentDifference;
using Luminumbra::Server::TerrainEditRoster;

namespace fs = std::filesystem;

namespace {
nlohmann::json EditStages(const TerrainEditRoster& edits) {
    const auto stage = [](const Luminumbra::Server::TerrainEditCheckpoint& point) {
        return nlohmann::json{{"world_hash", point.world_hash},
                              {"sub_hashes", {{"terrain", point.terrain}}},
                              {"sdf", point.samples.sdf},
                              {"materials", point.samples.materials}};
    };
    return {{"center", {edits.center.x, edits.center.y, edits.center.z}},
            {"initial", stage(edits.initial)},
            {"dig", stage(edits.dig)},
            {"fill", stage(edits.fill)},
            {"material", stage(edits.material)}};
}

// ---------------------------------------------------------------------------
//  heavy-mode oracle (Factorio "heavy mode", research Area 2 takeaway 5):
// tick N, SAVE, LOAD into a FRESH session, then resimulate M further ticks in
// BOTH the original and the loaded session and compare full + per-system
// hashes. Catches two bug classes the per-tick smoke cannot: (a) sim state not
// covered by the hash, and (b) save/load round-trip divergence. Reuses the
// existing WorldSaveService save/load machinery (GameSession::SaveWorldState +
// the runner's world_id boot path), so no new persistence format.
// ---------------------------------------------------------------------------

HeavyHashes CaptureHashes(Luminumbra::Server::ServerWorldRunner& runner) {
    HeavyHashes h;
    h.active_regions = runner.Session() && runner.Session()->ActiveRegionsEnabled();
    if (h.active_regions) {
        h.clock_bytes = runner.Session()->GetWorldClock().canonical_bytes();
        h.ledger_bytes = runner.Session()->GetActiveRegionLedger().canonical_bytes();
        // Diagnostic checkpoint only: bounded by the existing field-store admission caps.
        // Capture full canonical authority independently of the consumers' ambient hashes.
        h.field_page_bytes = runner.Session()->GetFieldPages().canonical_bytes();
        h.regional = Luminumbra::Server::RegionalHashes::Capture(
            *runner.Session(), h.ledger_bytes, h.field_page_bytes);
        h.ecology = runner.Session()->FoldClockIntoEcologyHash(h.regional.creatures);
        h.plants = runner.Session()->ComputePlantSubHash();
    }
    if (runner.Session()) {
        h.ground_objects = CaptureGroundObjects(runner.Session()->GetGroundObjects());
        h.ground_notifications = runner.Session()->CaptureGroundNotifications().canonical_bytes();
        if (const auto* field = runner.Session()->GetScentField()) {
            h.scent_bits = CaptureScentBits(*field);
        }
    }
    runner.ComputeWorldHashAndSubHashes(h.world_hash, h.sub);
    h.saved_entities = runner.ComputeSavedEntitiesHash();
    h.scent_hash = runner.Session() ? runner.Session()->ComputeScentSubHash() : std::string();
    return h;
}

HeavyOwnerCapture CaptureOwners(Luminumbra::Server::ServerWorldRunner& runner, bool enabled) {
    HeavyOwnerCapture capture;
    if (!enabled) {
        return capture;
    }
    auto* session = runner.Session();
    std::string bytes;
    if (!session || !session->IsSimulationTickBoundary() || !session->GetWorldSystem() ||
        !session->CaptureOwnerContinuation(bytes) ||
        !Luminumbra::Persistence::DecodeOwnerContinuation(bytes, capture.owners)) {
        return capture;
    }
    capture.scheduler = Luminumbra::Server::CaptureHeavyOwnerScheduler(
        session->ActiveRegionsEnabled(),
        session->GetWorldClock(),
        session->GetActiveRegionLedger(),
        session->GetWorldSystem()->GetWaterSimWindowCursor());
    capture.captured = true;
    return capture;
}

// Equality (AuthoritativeStateEqual / MeshEqual) and the subsystem table, with the
// rationale for excluding mesh from the oracle's equality, live in
// luminumbra_server/HeavyComparison.h.

nlohmann::json HeavyHashJson(const HeavyHashes& h) {
    auto ground_objects = nlohmann::json::array();
    for (const auto& object : h.ground_objects) {
        ground_objects.push_back(
            {{"id", object.id},
             {"type", object.type},
             {"x_mm", object.x_mm},
             {"y_mm", object.y_mm},
             {"z_mm", object.z_mm},
             {"spawn_tick", object.spawn_tick},
             {"active_age", object.active_age},
             {"despawn_after", object.despawn_after},
             {"payload", object.payload},
             {"flags", object.flags},
             {"condition", object.state.condition},
             {"made_tick", object.state.made_tick},
             {"tool_serial", object.state.tool_serial},
             {"cell_serial", object.state.cell.serial},
             {"cell_charge", object.state.cell.charge},
             {"cell_progress", object.state.cell.progress},
             {"cell_damaged", object.state.cell.damaged},
             {"cell_last_turn_plus_one", object.state.cell.last_turn_plus_one}});
    }
    nlohmann::json result{
        {"world_hash", h.world_hash},
        {"ground_objects", std::move(ground_objects)},
        {"ground_notifications", h.ground_notifications},
        {"scent_grid_values", h.scent_bits.size()},
        {"saved_entities", h.saved_entities},
        {"sub_hashes",
         {
             {"terrain", h.sub.terrain},
             {"mesh", h.sub.mesh},
             {"water", h.sub.water},
             {"entities", h.sub.entities},
             {"wind", h.sub.wind},
             {"weather", h.sub.weather},
             {"aether", h.sub.aether},
             {"aether_state", h.sub.aether_state},
             {"scents", h.scent_hash},
         }},
    };
    auto& sub = result["sub_hashes"];
    for (const auto& [id, hash] : h.sub.contributors)
        sub[id] = hash;
    if (h.active_regions) {
        h.regional.AppendTo(sub);
        sub["ecology"] = h.ecology;
        sub["plants"] = h.plants;
        result["field_pages"] = {
            {"present", !h.field_page_bytes.empty()},
            {"canonical_byte_count", h.field_page_bytes.size()},
            {"fingerprint", Luminumbra::Persistence::StableChecksum(h.field_page_bytes)}};
    }
    return result;
}

} // namespace

int RunHeavy(const ServerCliOptions& options,
             const Luminumbra::world::OwnerContinuationOptions& profile) try {
    LUMINUMBRA_CORE_INFO(
        "Headless server HEAVY oracle: preset={} seed={} ticks={} resim={} radius={}/{}",
        options.preset,
        options.seed,
        options.ticks,
        options.heavy_resim,
        options.surface_radius,
        options.collision_radius);

    // --- : boot the ORIGINAL session, tick N, SAVE its state. ---
    Luminumbra::Server::ServerWorldRunnerConfig cfgOrig = RunnerConfigFrom(options);
    cfgOrig.world_id.clear();
    cfgOrig.world_name = "Heavy Original";
    cfgOrig.heavy_snapshot = true;
    cfgOrig.autosave_interval_ticks = 0; // explicit save below; no autosave noise
    if (!Luminumbra::Server::UseDurableBodies(cfgOrig))
        return 1;

    // Both runners and the full snapshot share this fresh world's save directory.
    Luminumbra::Server::ThrowawaySaveDirGuard save_cleanup;
    Luminumbra::Server::ServerWorldRunner original(std::move(cfgOrig), profile);
    if (!original.Boot()) {
        LUMINUMBRA_CORE_ERROR("heavy: original session failed to boot");
        return 1;
    }
    save_cleanup.Arm(original.Session()->GetWorldSaveDir());
    std::optional<TerrainEditRoster> edits;
    nlohmann::json terrain_samples;
    if (options.edited_terrain) {
        edits = original.ApplyTerrainEdits();
    }
    const auto check_terrain =
        [&](const char* stage, Luminumbra::Server::ServerWorldRunner& runner, std::uint64_t tick) {
            if (!edits.has_value()) {
                return;
            }
            const auto observed = edits->Observe(*runner.Session());
            if (runner.TickCount() != tick || observed != edits->material.samples) {
                throw std::runtime_error(std::string("Edited terrain diverged at ") + stage);
            }
            terrain_samples[stage] = {
                {"tick", tick}, {"sdf", observed.sdf}, {"materials", observed.materials}};
        };
    const auto pre_save_ticks = original.RunFixedTicks(options.ticks);
    if (pre_save_ticks.region_fault || pre_save_ticks.ticks_executed != options.ticks) {
        LUMINUMBRA_CORE_ERROR("heavy: incomplete run before snapshot at tick {}",
                              pre_save_ticks.ticks_executed);
        return 1; // save_cleanup removes the throwaway world after runner shutdown.
    }

    // Persist the COMPLETE streamed-chunk set (a never-edited world has no dirty
    // chunks, so the dirty-gated GameSession::SaveWorldState would write
    // nothing; the heavy oracle needs the full set on disk to adopt on load).
    const std::size_t saved_chunks = original.SaveFullSnapshot();
    const std::string world_id = original.Session()->GetMetadata().worldId;
    const fs::path save_dir = original.Session()->GetWorldSaveDir();
    // the rotating sim-window cursor at save — the loaded session must
    // restore exactly this value or resim picks different windows and diverges.
    const std::size_t cursor_at_save =
        original.Session()->GetWorldSystem()->GetWaterSimWindowCursor();
    if (saved_chunks == 0 || world_id.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: SaveFullSnapshot wrote no chunks (world_id='{}')", world_id);
        return 1;
    }
    const HeavyHashes orig_at_save = CaptureHashes(original);
    check_terrain("original_at_save", original, options.ticks);
    const HeavyOwnerCapture orig_at_save_owners =
        CaptureOwners(original, profile.owner_continuation);

    // --- : LOAD a FRESH session from the saved world_id. ---
    Luminumbra::Server::ServerWorldRunnerConfig cfgLoad = RunnerConfigFrom(options);
    cfgLoad.world_id = world_id;
    cfgLoad.world_name = "Heavy Loaded";
    cfgLoad.heavy_snapshot = true;
    cfgLoad.autosave_interval_ticks = 0;
    if (!Luminumbra::Server::UseDurableBodies(cfgLoad))
        return 1;

    Luminumbra::Server::ServerWorldRunner loaded(std::move(cfgLoad), profile);
    if (!loaded.Boot()) {
        LUMINUMBRA_CORE_ERROR("heavy: loaded session failed to boot from world_id '{}'", world_id);
        return 1;
    }
    const HeavyHashes loaded_at_load = CaptureHashes(loaded);
    check_terrain("loaded_at_load", loaded, options.ticks);
    const HeavyOwnerCapture loaded_at_load_owners =
        CaptureOwners(loaded, profile.owner_continuation);
    const std::size_t cursor_at_load =
        loaded.Session()->GetWorldSystem()->GetWaterSimWindowCursor();

    // --- : resimulate M further ticks on BOTH sessions. ---
    const auto orig_resim = original.RunFixedTicks(options.heavy_resim);
    if (orig_resim.region_fault || orig_resim.ticks_executed != options.heavy_resim) {
        LUMINUMBRA_CORE_ERROR("heavy: incomplete original resimulation at tick {}",
                              orig_resim.ticks_executed);
        return 1;
    }
    const auto loaded_resim = loaded.RunFixedTicks(options.heavy_resim);
    if (loaded_resim.region_fault || loaded_resim.ticks_executed != options.heavy_resim) {
        LUMINUMBRA_CORE_ERROR("heavy: incomplete loaded resimulation at tick {}",
                              loaded_resim.ticks_executed);
        return 1;
    }
    const HeavyHashes orig_final = CaptureHashes(original);
    const HeavyOwnerCapture orig_final_owners = CaptureOwners(original, profile.owner_continuation);
    const HeavyHashes loaded_final = CaptureHashes(loaded);
    const auto final_tick = options.ticks + options.heavy_resim;
    check_terrain("original_final", original, final_tick);
    check_terrain("loaded_final", loaded, final_tick);
    const HeavyOwnerCapture loaded_final_owners = CaptureOwners(loaded, profile.owner_continuation);

    // The loaded session, immediately after load, must match the original at
    // save on AUTHORITATIVE sim state (terrain/water/entities/ground objects). Mesh is tracked
    // informationally (see AuthoritativeStateEqual rationale).
    const std::string roundtrip_owner_difference = HeavyOwnerDifference(
        profile.owner_continuation, orig_at_save_owners, loaded_at_load_owners);
    const bool roundtrip_ok =
        SavedStateEqual(orig_at_save, loaded_at_load) && roundtrip_owner_difference.empty();
    if (!roundtrip_owner_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: roundtrip differs in {}", roundtrip_owner_difference);
    }
    const std::string roundtrip_scent_difference = ScentDifference(orig_at_save, loaded_at_load);
    const std::string roundtrip_field_page_difference =
        FieldPageDifference(orig_at_save, loaded_at_load);
    if (!roundtrip_field_page_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: saved field authority differs in {}",
                              roundtrip_field_page_difference);
    }
    if (!roundtrip_scent_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: saved scent differs in {}", roundtrip_scent_difference);
    }
    const bool roundtrip_mesh_match = MeshEqual(orig_at_save, loaded_at_load);
    const std::string roundtrip_ground_difference =
        GroundObjectDifference(orig_at_save, loaded_at_load);
    if (!roundtrip_ground_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: round-trip differs in {}", roundtrip_ground_difference);
    }

    const std::string resim_owner_difference =
        HeavyOwnerDifference(profile.owner_continuation, orig_final_owners, loaded_final_owners);
    const bool resim_ok =
        AuthoritativeStateEqual(orig_final, loaded_final) && resim_owner_difference.empty();
    if (!resim_owner_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: resim differs in {}", resim_owner_difference);
    }
    const std::string resim_scent_difference = ScentDifference(orig_final, loaded_final);
    const std::string resim_field_page_difference = FieldPageDifference(orig_final, loaded_final);
    if (!resim_field_page_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: resim field authority differs in {}",
                              resim_field_page_difference);
    }
    if (!resim_scent_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: resim scent differs in {}", resim_scent_difference);
    }
    const bool resim_mesh_match = MeshEqual(orig_final, loaded_final);
    const std::string resim_ground_difference = GroundObjectDifference(orig_final, loaded_final);
    if (!resim_ground_difference.empty()) {
        LUMINUMBRA_CORE_ERROR("heavy: resim differs in {}", resim_ground_difference);
    }

    //  diagnostic: on a water resim mismatch, localize it — which chunks,
    // which fields. Field-by-field compare over both sessions' chunk snapshots.
    if (orig_final.sub.water != loaded_final.sub.water) {
        auto orig_chunks = original.Session()->GetWorldSystem()->snapshot_streamed_chunks();
        auto loaded_chunks = loaded.Session()->GetWorldSystem()->snapshot_streamed_chunks();
        std::unordered_map<Luminumbra::ChunkID, std::shared_ptr<Luminumbra::Chunk>> loaded_by_id;
        for (const auto& c : loaded_chunks)
            if (c)
                loaded_by_id[c->get_id()] = c;
        std::size_t diff_depth = 0, diff_bed = 0, diff_flux = 0, diff_sleep = 0, diff_ticks = 0,
                    diff_level = 0, diff_delta = 0, printed = 0;
        for (const auto& oc : orig_chunks) {
            if (!oc)
                continue;
            auto it = loaded_by_id.find(oc->get_id());
            if (it == loaded_by_id.end())
                continue;
            const auto& lc = it->second;
            const bool d_depth = oc->water_depth_mm != lc->water_depth_mm;
            const bool d_bed = oc->water_bed_mm != lc->water_bed_mm;
            const bool d_flux = oc->water_edge_flux != lc->water_edge_flux;
            const bool d_sleep = oc->is_water_sleeping.load() != lc->is_water_sleeping.load();
            const bool d_ticks = oc->ticks_below_threshold != lc->ticks_below_threshold;
            const bool d_level = oc->water_level_data != lc->water_level_data;
            const bool d_delta = oc->max_water_delta_last_tick != lc->max_water_delta_last_tick;
            diff_depth += d_depth;
            diff_bed += d_bed;
            diff_flux += d_flux;
            diff_sleep += d_sleep;
            diff_ticks += d_ticks;
            diff_level += d_level;
            diff_delta += d_delta;
            if ((d_depth || d_flux || d_sleep || d_ticks) && printed < 8) {
                ++printed;
                const auto cc = oc->get_coords();
                LUMINUMBRA_CORE_ERROR(
                    "water resim diff chunk ({},{},{}): depth={} bed={} flux={} sleep={} "
                    "(o={} l={}) tbt={} (o={} l={}) level={} delta={}",
                    cc.x,
                    cc.y,
                    cc.z,
                    d_depth,
                    d_bed,
                    d_flux,
                    d_sleep,
                    oc->is_water_sleeping.load(),
                    lc->is_water_sleeping.load(),
                    d_ticks,
                    oc->ticks_below_threshold,
                    lc->ticks_below_threshold,
                    d_level,
                    d_delta);
            }
        }
        LUMINUMBRA_CORE_ERROR(
            "water resim diff totals over {} chunks: depth={} bed={} flux={} sleep={} "
            "ticks_below={} level={} delta={}",
            orig_chunks.size(),
            diff_depth,
            diff_bed,
            diff_flux,
            diff_sleep,
            diff_ticks,
            diff_level,
            diff_delta);
    }
    // the settle CONTRACT that makes save/load water round-trip — the
    // FRESH (original) boot leaves zero uninitialized chunks; the LOADED boot skips
    // the water settle entirely (water paused through Boot, restored mid-flow state
    // authoritative, resuming from the persisted sim-window cursor). A violated
    // contract is exactly the water-roundtrip hazard this oracle measures. A global
    // all-asleep fixed point does not exist (boundary limit cycles + wake
    // propagation), so awake > 0 is expected and NOT asserted.
    const auto& settle_orig = original.GetBootSettleStats();
    const auto& settle_loaded = loaded.GetBootSettleStats();
    const bool settle_orig_ok = Luminumbra::Server::HeavyBootSettleContract(
        settle_orig.water_chunks,
        settle_orig.uninited,
        settle_orig.water_settle_skipped,
        orig_at_save.active_regions &&
            original.Session()->CaptureWorldPreparationOptions().regional_water);
    const bool settle_loaded_ok = Luminumbra::Server::HeavyBootSettleContract(
        settle_loaded.water_chunks,
        settle_loaded.uninited,
        settle_loaded.water_settle_skipped,
        loaded_at_load.active_regions &&
            loaded.Session()->CaptureWorldPreparationOptions().regional_water);
    const bool settle_ok = settle_orig_ok && settle_loaded_ok && settle_loaded.water_settle_skipped;
    const bool passed = roundtrip_ok && resim_ok && settle_ok &&
                        pre_save_ticks.ticks_executed == options.ticks &&
                        orig_resim.ticks_executed == options.heavy_resim &&
                        loaded_resim.ticks_executed == options.heavy_resim;

    auto SettleJson = [](const Luminumbra::Server::ServerWorldRunner::BootSettleStats& s,
                         bool contract_ok) {
        return nlohmann::json{
            {"water_chunks", s.water_chunks},
            {"awake", s.awake},
            {"uninited", s.uninited},
            {"iterations", s.iterations},
            {"water_settle_skipped", s.water_settle_skipped},
            {"contract_ok", contract_ok},
        };
    };

    nlohmann::json artifact{
        {"schema", "luminumbra.server_tick_heavy.v1"},
        {"generated_by", "luminumbra_server_app --heavy ()"},
        {"preset", options.preset},
        {"seed", options.seed},
        {"tick_rate_hz", 30.0},
        {"ticks_before_save", options.ticks},
        {"resim_ticks", options.heavy_resim},
        {"world_id", world_id},
        {"original_at_save", HeavyHashJson(orig_at_save)},
        {"loaded_at_load", HeavyHashJson(loaded_at_load)},
        {"roundtrip_match", roundtrip_ok},
        {"roundtrip_ground_difference", roundtrip_ground_difference},
        {"roundtrip_scent_difference", roundtrip_scent_difference},
        {"roundtrip_mesh_match", roundtrip_mesh_match},
        {"roundtrip_water_difference",
         orig_at_save.sub.water == loaded_at_load.sub.water
             ? ""
             : Luminumbra::WaterHashDifferenceSection(orig_at_save.sub.water,
                                                      loaded_at_load.sub.water)},
        {"original_final", HeavyHashJson(orig_final)},
        {"loaded_final", HeavyHashJson(loaded_final)},
        {"resim_match", resim_ok},
        {"resim_ground_difference", resim_ground_difference},
        {"resim_scent_difference", resim_scent_difference},
        {"resim_mesh_match", resim_mesh_match},
        {"resim_water_difference",
         orig_final.sub.water == loaded_final.sub.water
             ? ""
             : Luminumbra::WaterHashDifferenceSection(orig_final.sub.water,
                                                      loaded_final.sub.water)},
        {"boot_settle_original", SettleJson(settle_orig, settle_orig_ok)},
        {"boot_settle_loaded", SettleJson(settle_loaded, settle_loaded_ok)},
        {"settle_contract_ok", settle_ok},
        {"water_sim_cursor_at_save", cursor_at_save},
        {"water_sim_cursor_at_load", cursor_at_load},
        {"authoritative_sections",
         nlohmann::json::array(
             {"terrain", "water", "entities", "ground_objects", "ground_notifications", "scents"})},
        {"mesh_excluded_reason",
         "surface mesh is a deterministically-regenerated derived render artifact; async "
         "re-meshing across a save/load boundary reaches identical geometry via a different "
         "in-memory pending-mesh snapshot. Authoritative sim state (terrain/water/entities/ground "
         "objects/scents) "
         "round-trips exactly."},
        {"passed", passed},
    };

    if (edits.has_value()) {
        artifact["generated_by"] = "luminumbra_server_app --edited-terrain";
        artifact["edited_terrain"] = EditStages(*edits);
        for (const auto& [name, samples] : terrain_samples.items()) {
            artifact.at(name).update(samples);
        }
    }
    if (profile.owner_continuation) {
        artifact["roundtrip_owner_difference"] = roundtrip_owner_difference;
        artifact["resim_owner_difference"] = resim_owner_difference;
    }
    if (orig_at_save.active_regions || loaded_at_load.active_regions || orig_final.active_regions ||
        loaded_final.active_regions) {
        artifact["roundtrip_field_page_difference"] = roundtrip_field_page_difference;
        artifact["resim_field_page_difference"] = resim_field_page_difference;
        auto& sections = artifact["authoritative_sections"];
        sections.clear();
        for (const auto& row : Luminumbra::Server::HeavySubsystemTable()) {
            if (row.compared)
                sections.push_back(row.name);
        }
    }

    // Tear down both and clean up the throwaway save directory.
    original.Shutdown();
    loaded.Shutdown();
    if (!save_dir.empty()) {
        std::error_code ec;
        fs::remove_all(save_dir, ec);
    }

    if (!options.artifact_path.empty()) {
        const fs::path artifact_path(options.artifact_path);
        std::error_code ec;
        if (artifact_path.has_parent_path()) {
            fs::create_directories(artifact_path.parent_path(), ec);
        }
        std::ofstream out(artifact_path);
        if (!Luminumbra::Server::WriteJsonArtifact(out, artifact, options.artifact_path)) {
            return 1;
        }
        LUMINUMBRA_CORE_INFO("Heavy artifact written: {}", options.artifact_path);
    }

    if (!passed) {
        LUMINUMBRA_CORE_ERROR(
            "Headless server HEAVY FAILED: roundtrip_match={} resim_match={} "
            "settle_contract_ok={} (orig uninited={} awake={}; loaded uninited={} "
            "awake={} skipped={}) orig_save={} loaded_load={} orig_final={} loaded_final={}",
            roundtrip_ok,
            resim_ok,
            settle_ok,
            settle_orig.uninited,
            settle_orig.awake,
            settle_loaded.uninited,
            settle_loaded.awake,
            settle_loaded.water_settle_skipped,
            orig_at_save.world_hash,
            loaded_at_load.world_hash,
            orig_final.world_hash,
            loaded_final.world_hash);
        return 1;
    }

    LUMINUMBRA_CORE_INFO("Headless server HEAVY passed: round-trip + {}-tick resim hashes equal "
                         "(world_hash={})",
                         options.heavy_resim,
                         orig_final.world_hash);
    return 0;
} catch (const Luminumbra::Persistence::AuthorityCaptureRefused& error) {
    LUMINUMBRA_CORE_ERROR("heavy: authority hash capture refused (status={}); oracle aborted",
                          static_cast<int>(error.status()));
    return 1;
} catch (const std::runtime_error& error) {
    LUMINUMBRA_CORE_ERROR("heavy: {}", error.what());
    return 1;
}

int RunHeavy(const ServerCliOptions& options) {
    // Heavy creates its own fresh snapshot, so both boots use the record profile.
    // Scheduled weather does not support owner continuation in the runner.
    if (options.weather_schedule) {
        LUMINUMBRA_CORE_INFO("heavy: owner comparison skipped: weather schedule does not support "
                             "owner continuation");
    }
    return RunHeavy(options, {.owner_continuation = !options.weather_schedule});
}
