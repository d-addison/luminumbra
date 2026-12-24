#include "CaveRouteInternal.h"
#include "core/JobSystem.h"
#include "systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <utility>

namespace Luminumbra::World {
namespace {
namespace body = ::luminumbra::body;
using Sampler = Systems::SHIELD_WorldSystem;
using View = body::PreparedCollisionView;

bool CaptureWater(const Sampler& world, const View& view, std::vector<Caves::Grid>& water) {
    bool valid = true;
    for (const auto& column : std::span(view.columns).first(view.column_count)) {
        world.visit_resident_water(column.x, column.z, [&](const Chunk& chunk) {
            const int side = chunk.current_water_resolution.load();
            if (side < 2 || side > 32 || 32 % side != 0 ||
                chunk.water_bed_mm.size() != static_cast<std::size_t>(side * side) ||
                chunk.water_depth_mm.size() != chunk.water_bed_mm.size()) {
                valid = false;
                return;
            }
            water.push_back({column.x, column.z, side, chunk.water_bed_mm, chunk.water_depth_mm});
        });
    }
    return valid;
}

bool Valid(const Sampler& world, const View& view) {
    return view.valid && view.frozen && view.edit_revision == world.collision_edit_revision() &&
           view.column_count <= view.columns.size() && view.solid_count <= view.solids.size();
}

// Capture precisely the columns touched by the cube. Extra columns in a
// larger near ring and the order of incoming owners have no effect.
bool Capture(const Sampler& world, const View& source, Caves::Snapshot& snapshot) {
    auto& view = snapshot.view;
    const auto lo = snapshot.origin;
    const auto hi = lo + IVec3(kCaveWindowMetres - 1);
    for (int z = body::detail::ChunkOf(static_cast<float>(lo.z));
         z <= body::detail::ChunkOf(static_cast<float>(hi.z));
         ++z) {
        for (int x = body::detail::ChunkOf(static_cast<float>(lo.x));
             x <= body::detail::ChunkOf(static_cast<float>(hi.x));
             ++x) {
            const auto* column = body::detail::FindColumn(source, x, z);
            if (!column)
                return false;
            view.columns[view.column_count++] = *column;
            if (world.has_collision_sdf_override(x, z))
                snapshot.edited.emplace_back(x, z);
        }
    }
    auto columns = std::span(view.columns).first(view.column_count);
    std::sort(
        columns.begin(), columns.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    view.valid = view.frozen = true;
    view.edit_revision = source.edit_revision;
    view.solid_count = source.solid_count;
    std::copy_n(source.solids.begin(), view.solid_count, view.solids.begin());
    return CaptureWater(world, view, snapshot.water);
}

bool SameGeometry(const View& saved, const View& live) {
    if (live.edit_revision != saved.edit_revision || live.solid_count != saved.solid_count)
        return false;
    for (const auto& column : std::span(saved.columns).first(saved.column_count)) {
        const auto* now = body::detail::FindColumn(live, column.x, column.z);
        if (!now || now->id != column.id || now->heights != column.heights)
            return false;
        if (now->layers != column.layers &&
            (!now->layers || !column.layers || now->layers->digest != column.layers->digest))
            return false;
    }
    for (std::size_t i = 0; i < saved.solid_count; ++i) {
        const auto& a = saved.solids[i];
        const auto& b = live.solids[i];
        if (a.key != b.key || a.center != b.center || a.half_extents != b.half_extents ||
            a.yaw != b.yaw || a.velocity != b.velocity || a.yaw_rate != b.yaw_rate)
            return false;
    }
    return true;
}
} // namespace

// Retain just the local water grids and revision stamps, never a worker's
// sampler, collision view or mutable chunk handles.
struct CaveRouteEvidence {
    const Sampler* owner;
    u64 generation, terrain_edit, collision_edit;
    std::vector<IVec2> columns;
    std::vector<Caves::Grid> water;
};

bool CaveRouteCurrent(const CaveRoute& route, const Sampler& world) {
    const auto& stamp = route.evidence;
    if (!stamp || stamp->owner != &world ||
        stamp->generation != world.water_seed_terrain_generation() ||
        stamp->terrain_edit != world.terrain_edit_revision() ||
        stamp->collision_edit != world.collision_edit_revision())
        return false;
    std::size_t index = 0;
    bool current = true;
    for (const auto& c : stamp->columns) {
        world.visit_resident_water(c.x, c.y, [&](const Chunk& chunk) {
            if (index >= stamp->water.size()) {
                current = false;
                return;
            }
            const auto& grid = stamp->water[index++];
            current = current && grid.x == c.x && grid.z == c.y &&
                      grid.side == chunk.current_water_resolution.load() &&
                      grid.bed == chunk.water_bed_mm && grid.depth == chunk.water_depth_mm;
        });
    }
    return current && index == stamp->water.size();
}

struct CaveRouteSurvey::Pending {
    Caves::Snapshot snapshot;
    u64 generation = 0;
    u64 terrain_edit = 0;
    std::shared_ptr<CaveRoute> result;
    std::exception_ptr error;
    std::atomic<bool> done{false};

    static void Run(void* payload) {
        auto& job = *static_cast<Pending*>(payload);
        try {
            job.result = std::make_shared<CaveRoute>(Caves::Derive(job.snapshot));
        } catch (...) {
            job.error = std::current_exception();
        }
        job.done.store(true, std::memory_order_release);
    }
};

bool CaveRouteSurvey::schedule(
    JobSystem& jobs, u64 step, const Sampler& world, const View& view, IVec3 origin) {
    if (pending_ || (started_ && step <= last_step_) || !Valid(world, view))
        return false;
    for (int component : {origin.x, origin.y, origin.z}) {
        constexpr auto limit = kFarVolumeExactCoordinateLimitMeters - kCaveWindowMetres;
        if (component <= -limit || component >= limit)
            return false;
    }
    auto next = std::make_shared<Pending>();
    next->snapshot.origin = origin;
    if (!Capture(world, view, next->snapshot))
        return false;
    next->generation = world.water_seed_terrain_generation();
    next->terrain_edit = world.terrain_edit_revision();
    next->snapshot.sampler = world.capture_water_seed_sampler();
    if (!jobs.try_dispatch(Pending::Run, next, 64))
        return false;
    pending_ = std::move(next);
    last_step_ = step;
    started_ = true;
    return true;
}

bool CaveRouteSurvey::ready() const {
    return pending_ && pending_->done.load(std::memory_order_acquire);
}

std::shared_ptr<const CaveRoute> CaveRouteSurvey::take(const Sampler& world, const View& view) {
    if (!ready())
        return {};
    auto job = std::move(pending_);
    if (job->error)
        std::rethrow_exception(job->error);
    const auto& saved = job->snapshot;
    std::vector<Caves::Grid> water;
    if (!Valid(world, view) || job->generation != world.water_seed_terrain_generation() ||
        job->terrain_edit != world.terrain_edit_revision() ||
        job->result->terrain != ComputeTerrainParamsHash(world.get_params(), world.get_seed()) ||
        !SameGeometry(saved.view, view) || !CaptureWater(world, saved.view, water) ||
        water != saved.water)
        return {};
    auto stamp = std::make_shared<CaveRouteEvidence>();
    stamp->owner = &world;
    stamp->generation = job->generation;
    stamp->terrain_edit = job->terrain_edit;
    stamp->collision_edit = view.edit_revision;
    for (const auto& column : std::span(saved.view.columns).first(saved.view.column_count))
        stamp->columns.emplace_back(column.x, column.z);
    stamp->water = std::move(water);
    job->result->evidence = std::move(stamp);
    return std::move(job->result);
}
} // namespace Luminumbra::World
