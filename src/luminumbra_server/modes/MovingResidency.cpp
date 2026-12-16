#include "../ServerWorldRunner.h"
#include "JsonArtifact.h"
#include "Modes.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <set>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using Json = nlohmann::json;
using WorldSystem = Systems::SHIELD_WorldSystem;

struct Station {
    int x, z;
};

// The two legs belong to different worlds. Step 20 is both the terrain edit
// and the destination on the return trip. The slice shortens both legs.
constexpr int kSwap = 20;
constexpr Station Position(int step) {
    if (step <= 8)
        return {-8104 + 500 * step, -5304};
    return {-504 + 300 * (step - kSwap), -504 + 400 * (step - kSwap)};
}

struct Route {
    Json waypoints = Json::array();
    Station previous{};
    int distance = 0;

    void Reached(Station station, Json observation) {
        if (!waypoints.empty()) {
            const int dx = station.x - previous.x;
            const int dz = station.z - previous.z;
            if (dx * dx + dz * dz != 500 * 500)
                throw std::runtime_error("Invalid route stride");
            distance += 500;
        }
        previous = station;
        observation["x"] = station.x;
        observation["z"] = station.z;
        waypoints.push_back(std::move(observation));
    }
};

Json ResidentRegions(const WorldSystem& world) {
    // Sample live storage after publication. Parked chunks have left residency.
    // A mesh/LOD transition within that storage is not an eviction.
    std::set<world::RegionKey> regions;
    for (const auto& chunk : world.snapshot_streamed_chunks()) {
        const auto c = chunk->get_coords();
        regions.insert(world::ActiveRegionLedger::region_at(
            {static_cast<float>(c.x * CHUNK_SIZE_X), 0, static_cast<float>(c.z * CHUNK_SIZE_Z)}));
    }
    Json result = Json::array();
    for (const auto& region : regions)
        result.push_back({region.x, region.z});
    return result;
}

struct EditProbe {
    IVec3 coords{};
    std::vector<float> sdf;

    void Dig(world::GameSession& session, const Vec3& ground, int radius) {
        auto& world = *session.GetWorldSystem();
        const float metres = static_cast<float>(radius);
        if (!world.PrepareTerrainVoxelEdit(ground, metres) ||
            world.EditTerrainVoxel(ground, metres, false, session.GetPhysicsSystem()) <= 0)
            throw std::runtime_error("Route edit failed");
        world.wait_for_streaming_jobs();
        coords = WorldSystem::world_to_chunk_coords(ground);
        const auto live = world.find_streamed_chunk(coords);
        if (!live || !live->is_voxel_data_dirty() || live->sdf_data.empty())
            throw std::runtime_error("Missing edited terrain");
        sdf = live->sdf_data;
    }

    const char* Observe(const WorldSystem& world) const {
        if (const auto live = world.find_streamed_chunk(coords)) {
            if (live->sdf_data != sdf)
                throw std::runtime_error("Live route edit changed");
            return "live";
        }
        for (const auto& parked : world.snapshot_parked_chunks()) {
            if (parked->get_coords() == coords && parked->sdf_data == sdf)
                return "parked";
        }
        throw std::runtime_error("Missing parked route edit");
    }
};

Json DriveWorld(const std::string& root, int start, int turn, int radius, Route& route) {
    const bool returning = start == kSwap;
    Server::ServerWorldRunnerConfig config;
    config.root_path = root;
    config.seed = returning ? "7331" : "1337";
    config.surface_radius = config.collision_radius = config.test_streaming_radius_cap = 1;
    config.availability_trace = true;
    Server::ThrowawaySaveDirGuard cleanup;
    Server::ServerWorldRunner runner(std::move(config));
    if (!runner.Boot())
        throw std::runtime_error("Route boot failed: " + runner.GetBootError());
    auto& session = *runner.Session();
    cleanup.Arm(session.GetWorldSaveDir());
    auto& world = *session.GetWorldSystem();
    EditProbe edit;
    const int finish = returning ? 2 * turn - kSwap : kSwap - 1;
    for (int step = start; step <= finish; ++step) {
        const auto station = Position(step <= turn ? step : 2 * turn - step);
        const float x = static_cast<float>(station.x), z = static_cast<float>(station.z);
        const Vec3 ground{x, world.GetTerrainHeightAt(x, z), z};

        // Four fixed ticks span one production streaming activation. Drain the
        // admitted work before sampling storage or capturing a checkpoint.
        const auto report = runner.RunFixedTicks(4, ground);
        if (report.region_fault || report.ticks_executed != 4)
            throw std::runtime_error("Incomplete route tick: " + report.region_fault_message);
        world.wait_for_streaming_jobs();
        world.sync_water_authority();
        const auto anchor = world.find_streamed_chunk(WorldSystem::world_to_chunk_coords(ground));
        if (!anchor ||
            (anchor->get_state() != ChunkState::Idle && anchor->get_state() != ChunkState::Ready))
            throw std::runtime_error("Did not reach waypoint " + std::to_string(step));

        const auto& trace = runner.AvailabilityTrace();
        if (trace.size() < 4 || trace.size() != runner.TickCount())
            throw std::runtime_error("Incomplete route availability trace");
        Json availability = Json::array();
        for (const auto& sample : std::span(trace).last(4))
            availability.push_back(sample.second);
        Json point{{"seed", session.GetMetadata().seed},
                   {"tick", runner.TickCount()},
                   {"availability", std::move(availability)}};
        if (step == kSwap)
            edit.Dig(session, ground, radius);
        if (returning)
            point["edit"] = edit.Observe(world);
        point["resident_regions"] = ResidentRegions(world);
        route.Reached(station, std::move(point));
    }

    const auto hashes =
        session.CaptureAuthorityHashes({}, Persistence::AuthorityCaptureParts::Composite);
    if (!hashes.capture || session.GetRegionSchedulerFault())
        throw std::runtime_error("Route authority capture refused");
    return {{"world_hash", hashes.capture->composite}, {"chunk_hash", hashes.capture->chunk}};
}
} // namespace

int RunMovingResidency(const ServerCliOptions& options) try {
    const auto& mode = options.residency_route;
    const bool full = mode == "full" || mode == "full-control";
    if ((!full && mode != "slice" && mode != "slice-control") || options.artifact_path.empty())
        throw std::invalid_argument("Supply a route profile and artifact path");
    const int radius = mode.ends_with("-control") ? 3 : 2;
    const int turn = full ? 30 : 22;
    Route route;
    const auto initial = DriveWorld(options.root, full ? 0 : 18, turn, radius, route);
    const auto final = DriveWorld(options.root, kSwap, turn, radius, route);
    const Json result{
        {"job_throttle",
         std::stoull(Luminumbra::Core::ReadEnvironment("LUMINUMBRA_JOB_THROTTLE").value_or("0"))},
        {"edit_radius_m", radius},
        {"pre_swap", initial},
        {"final", final},
        {"distance_m", route.distance},
        {"waypoints_reached", route.waypoints.size()},
        {"waypoints", std::move(route.waypoints)}};
    std::ofstream output(options.artifact_path, std::ios::binary);
    return Luminumbra::Server::WriteJsonArtifact(output, result, options.artifact_path) ? 0 : 1;
} catch (const std::exception& error) {
    LUMINUMBRA_CORE_ERROR("Moving residency failed: {}", error.what());
    return 1;
}
