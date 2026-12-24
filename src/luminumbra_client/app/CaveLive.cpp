#include "app/CaveLive.h"

#include "luminumbra_common/body/CollisionView.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <utility>

namespace Luminumbra::Client::App {
namespace {
constexpr float kSearchMetres = 80;
constexpr float kDropMetres = 112; // Beyond the search, so an opening does not flicker.
constexpr unsigned kIdleTicks = 30;
constexpr unsigned kRetryTicks = 600; // After a refusal with no edit to explain it.

struct FitJob {
    std::shared_ptr<const World::CaveRoute> route;
    CaveSetPtr set;
    std::shared_ptr<const CaveDressing> result;
    std::atomic<bool> done{false};

    static void Run(void* payload) {
        auto& job = *static_cast<FitJob*>(payload);
        try {
            job.result = PlanCaveDressing(job.route, *job.set);
        } catch (const std::exception&) {
            job.result.reset();
        }
        job.done.store(true, std::memory_order_release);
    }
};

std::tuple<int, int, int> Key(IVec3 v) {
    return {v.x, v.y, v.z};
}

float Away(IVec3 origin, Vec3 eye) {
    constexpr float half = World::kCaveWindowMetres / 2.f;
    return std::hypot(static_cast<float>(origin.x) + half - eye.x,
                      static_cast<float>(origin.z) + half - eye.z);
}
} // namespace

std::vector<IVec3> CaveMouthWindows(const Systems::SHIELD_WorldSystem& world, Vec3 eye) {
    const float cell = world.SurfaceBreakCellSize();
    if (!(cell > 0))
        return {};
    struct Mouth {
        float away, x, z, radius;
    };
    std::vector<Mouth> mouths;
    const int reach = static_cast<int>(std::ceil(kSearchMetres / cell)) + 1;
    const int cx = static_cast<int>(std::floor(eye.x / cell));
    const int cz = static_cast<int>(std::floor(eye.z / cell));
    for (int dz = -reach; dz <= reach; ++dz) {
        for (int dx = -reach; dx <= reach; ++dx) {
            const auto found = world.SurfaceBreakInCell(cx + dx, cz + dz);
            const float away = std::hypot(found.x - eye.x, found.z - eye.z);
            if (found.found && away <= kSearchMetres)
                mouths.push_back({away, found.x, found.z, found.radius});
        }
    }
    std::ranges::sort(mouths, {}, [](const Mouth& m) { return std::tuple(m.away, m.x, m.z); });

    std::vector<IVec3> result;
    constexpr int half = World::kCaveWindowMetres / 2;
    for (const auto& mouth : mouths) {
        // The rim stands eight metres under the top of the window.
        const float rim = world.GetTerrainHeightAt(mouth.x + mouth.radius, mouth.z);
        const int y = static_cast<int>(std::floor(rim)) - (World::kCaveWindowMetres - 8);
        const float r = mouth.radius;
        for (const auto& [ox, oz] : {std::pair{0.f, 0.f}, {r, 0.f}, {-r, 0.f}, {0.f, r}, {0.f, -r}})
            result.emplace_back(static_cast<int>(std::floor(mouth.x + ox)) - half,
                                y,
                                static_cast<int>(std::floor(mouth.z + oz)) - half);
    }
    return result;
}

struct CaveLive::Work {
    enum class Stage {
        Idle,
        Capturing,
        Surveying,
        Fitting
    };
    Stage stage = Stage::Idle;
    const Systems::SHIELD_WorldSystem* world = nullptr;
    std::uint64_t generation = 0, terrainEdit = 0, collisionEdit = 0;
    int seed = 0;
    std::uint64_t ticks = 0, idleUntil = 0, step = 0;
    World::CaveRouteSurvey survey;
    std::unique_ptr<::luminumbra::body::PreparedCollisionView> view;
    std::size_t sampled = 0;
    IVec3 origin{};
    std::shared_ptr<FitJob> fit;
    bool published = false;
    std::uint64_t publishedTerrain = 0, publishedCollision = 0;
    // Windows that gave nothing, and windows to leave alone for a while.
    std::set<std::tuple<int, int, int>> empty;
    std::map<std::tuple<int, int, int>, std::uint64_t> held;
};

CaveLive::CaveLive(Windows source)
    : windows(std::move(source)) {}
CaveLive::CaveLive()
    : CaveLive(CaveMouthWindows) {}
CaveLive::~CaveLive() = default;
CaveLive::CaveLive(CaveLive&&) noexcept = default;
CaveLive& CaveLive::operator=(CaveLive&&) noexcept = default;

void CaveLive::Reset() {
    work.reset(); // Running jobs own their payloads.
}

void CaveLive::Forget(IVec3 origin) {
    work->empty.insert(Key(origin));
    work->stage = Work::Stage::Idle;
}

void CaveLive::Tick(JobSystem& jobs,
                    const Systems::SHIELD_WorldSystem& world,
                    Vec3 eye,
                    CavePresentation& presentation,
                    const CaveSetPtr& pack) {
    if (work && (work->world != &world || work->seed != world.get_seed() ||
                 work->generation != world.water_seed_terrain_generation())) {
        Reset();
        presentation.fitted.reset();
    }
    if (!work) {
        work = std::make_unique<Work>();
        work->world = &world;
        work->seed = world.get_seed();
        work->generation = world.water_seed_terrain_generation();
        work->terrainEdit = world.terrain_edit_revision();
        work->collisionEdit = world.collision_edit_revision();
    }
    auto& w = *work;
    ++w.ticks;
    const bool edited = w.terrainEdit != world.terrain_edit_revision() ||
                        w.collisionEdit != world.collision_edit_revision();
    if (edited) {
        // Digging can open a route where there was none, or move a mount.
        w.terrainEdit = world.terrain_edit_revision();
        w.collisionEdit = world.collision_edit_revision();
        w.empty.clear();
        w.held.clear();
        w.idleUntil = 0;
        if (w.stage == Work::Stage::Capturing)
            w.stage = Work::Stage::Idle;
    }

    if (w.published) {
        if (!presentation.fitted) {
            // Retired by the presentation. An edit since publication explains it, whichever
            // frame saw it; anything else would only repeat, so wait.
            w.published = false;
            if (w.publishedTerrain == world.terrain_edit_revision() &&
                w.publishedCollision == world.collision_edit_revision())
                w.held[Key(w.origin)] = w.ticks + kRetryTicks;
        } else if (Away(w.origin, eye) > kDropMetres) {
            presentation.fitted.reset();
            w.published = false;
            w.idleUntil = 0;
        } else {
            return;
        }
    }

    switch (w.stage) {
        case Work::Stage::Idle: {
            if (w.ticks < w.idleUntil)
                return;
            w.idleUntil = w.ticks + kIdleTicks;
            for (const IVec3 origin : windows(world, eye)) {
                const auto held = w.held.find(Key(origin));
                if (w.empty.contains(Key(origin)) ||
                    (held != w.held.end() && w.ticks < held->second))
                    continue;
                w.origin = origin;
                w.view = std::make_unique<::luminumbra::body::PreparedCollisionView>();
                const auto first = Systems::SHIELD_WorldSystem::world_to_chunk_coords(Vec3(origin));
                const auto last = Systems::SHIELD_WorldSystem::world_to_chunk_coords(
                    Vec3(origin + IVec3(World::kCaveWindowMetres - 1)));
                for (int z = first.z; z <= last.z; ++z) {
                    for (int x = first.x; x <= last.x; ++x) {
                        auto& column = w.view->columns.at(w.view->column_count++);
                        column.x = x;
                        column.z = z;
                        column.id = Chunk::calculate_id({x, 0, z});
                    }
                }
                std::ranges::sort(std::span(w.view->columns).first(w.view->column_count),
                                  {},
                                  [](const auto& column) { return column.id; });
                w.sampled = 0;
                w.stage = Work::Stage::Capturing;
                return;
            }
            return;
        }
        case Work::Stage::Capturing: {
            // One column per tick: the only terrain sampling on the owner thread.
            if (w.sampled < w.view->column_count) {
                auto& column = w.view->columns[w.sampled++];
                if (!world.sample_simulation_collision(
                        column.x, column.z, column.heights, {}, &column.layers))
                    Forget(w.origin);
                return;
            }
            w.view->edit_revision = world.collision_edit_revision();
            w.view->valid = w.view->frozen = true;
            if (w.survey.schedule(jobs, ++w.step, world, *w.view, w.origin))
                w.stage = Work::Stage::Surveying;
            return; // A full job queue is retried on the next tick.
        }
        case Work::Stage::Surveying: {
            if (!w.survey.ready())
                return;
            std::shared_ptr<const World::CaveRoute> route;
            try {
                route = w.survey.take(world, *w.view);
            } catch (const std::exception&) {
                Forget(w.origin);
                return;
            }
            if (!route) { // The world moved under the survey.
                w.stage = Work::Stage::Idle;
                return;
            }
            if (route->access != World::CaveAccess::Walkable) {
                Forget(w.origin);
                w.idleUntil = 0;
                return;
            }
            if (!pack && !engine)
                engine = MakeEngineCaveSet();
            auto fit = std::make_shared<FitJob>();
            fit->route = std::move(route);
            fit->set = pack ? pack : engine;
            if (!jobs.try_dispatch(FitJob::Run, fit, 64)) {
                w.stage = Work::Stage::Idle;
                return;
            }
            w.fit = std::move(fit);
            w.stage = Work::Stage::Fitting;
            return;
        }
        case Work::Stage::Fitting: {
            if (!w.fit->done.load(std::memory_order_acquire))
                return;
            const auto fit = std::exchange(w.fit, nullptr);
            if (!fit->result) {
                Forget(w.origin);
            } else if (World::CaveRouteCurrent(*fit->route, world)) {
                presentation.fitted = fit->result;
                w.published = true;
                w.publishedTerrain = world.terrain_edit_revision();
                w.publishedCollision = world.collision_edit_revision();
                w.stage = Work::Stage::Idle;
            } else {
                w.stage = Work::Stage::Idle;
            }
            return;
        }
    }
}
} // namespace Luminumbra::Client::App
