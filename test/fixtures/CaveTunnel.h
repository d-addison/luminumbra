#pragma once

#include "TerrainFixtureParams.h"
#include "body/BodySweep.h"
#include "body/CollisionView.h"
#include "core/JobSystem.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/CaveRoute.h"
#include "world/TerrainCollision.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace CaveFixture {
namespace body = luminumbra::body;
namespace terrain = Luminumbra::World;
using Luminumbra::Chunk;
using Luminumbra::IVec3;
using Luminumbra::Vec3;
using Sampler = Luminumbra::Systems::SHIELD_WorldSystem;
using View = body::PreparedCollisionView;
using Route = terrain::CaveRoute;
using Access = terrain::CaveAccess;
using Json = nlohmann::json;

inline std::unique_ptr<View> Collision(const Sampler& world, IVec3 origin, bool reverse = false) {
    auto view = std::make_unique<View>();
    const auto first = Sampler::world_to_chunk_coords(Vec3(origin));
    const auto last = Sampler::world_to_chunk_coords(Vec3(origin + IVec3(31)));
    for (int z = first.z; z <= last.z; ++z) {
        for (int x = first.x; x <= last.x; ++x) {
            auto& column = view->columns[view->column_count++];
            column.x = x;
            column.z = z;
            column.id = Chunk::calculate_id({x, 0, z});
        }
    }
    auto columns = std::span(view->columns).first(view->column_count);
    if (reverse)
        std::reverse(columns.begin(), columns.end());
    for (auto& c : columns) {
        if (!world.sample_simulation_collision(c.x, c.z, c.heights, {}, &c.layers))
            throw std::runtime_error("Cave collision refused a survey column");
    }
    view->edit_revision = world.collision_edit_revision();
    view->valid = view->frozen = true;
    return view;
}

struct Surveys {
    Luminumbra::JobSystem jobs;
    terrain::CaveRouteSurvey survey;
    Luminumbra::u64 step = 0;

    Surveys() {
        jobs.startup(1);
    }

    std::shared_ptr<const Route> finish(const Sampler& world, const View& view) {
        while (!survey.ready())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return survey.take(world, view);
    }

    std::shared_ptr<const Route> run(const Sampler& world, const View& view, IVec3 origin) {
        if (!survey.schedule(jobs, ++step, world, view, origin))
            throw std::runtime_error("Cave survey admission refused");
        auto route = finish(world, view);
        if (!route)
            throw std::runtime_error("Cave survey result unexpectedly stale");
        return route;
    }
};

// A single dry lane crosses both signed chunk seams. The last five metres
// at the west end are open to the sky and the other three sides have walls.
inline std::unique_ptr<Sampler> Tunnel(bool reverse, bool closed = false) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 12.5f;
    params.continental_spline = {{{-1, 0}}, {{1, 0}}};
    auto world = std::make_unique<Sampler>(nullptr, nullptr, params, 424242);
    std::array<IVec3, 4> coords{{{-1, 0, -1}, {0, 0, -1}, {-1, 0, 0}, {0, 0, 0}}};
    if (reverse)
        std::reverse(coords.begin(), coords.end());
    for (const auto& c : coords) {
        auto slab = std::make_shared<Chunk>(c);
        world->GenerateChunkData(*slab);
        for (int z = 0; z <= 16; ++z) {
            for (int x = 0; x <= 16; ++x) {
                const int wx = c.x * 16 + x;
                if (std::abs(c.z * 16 + z) > 2 || (closed && wx == -10))
                    continue;
                for (int y = 5; y <= (wx < -11 ? 12 : 8); ++y)
                    slab->sdf_data[static_cast<std::size_t>(x + 17 * (y + 17 * z))] = 0.5f;
            }
        }
        slab->mark_voxel_data_dirty();
        slab->current_water_resolution.store(16);
        slab->water_bed_mm.assign(256, 4500);
        slab->water_depth_mm.assign(256, 0);
        slab->has_water_sim.store(true);
        if (!world->adopt_streamed_chunk(slab))
            throw std::runtime_error("Tunnel slab refused");
    }
    return world;
}

// Replay the exported path independently in both directions with the
// controller dimensions and the additional 100 mm of standing clearance.
inline void Replay(const View& view, const Route& route) {
    const auto manifest = Json::parse(terrain::CaveSocketManifest(route));
    const auto& path = manifest.at("clearance").at("keep_clear_base_path_m");
    ASSERT_EQ(path.size(), 3 * route.edges.size() + 1);
    body::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes.front().a = {0, 400, 0};
    shapes.shapes.front().b = {0, 2300, 0};
    shapes.shapes.front().radius = 400;
    const auto point = [&](std::size_t i) {
        const auto& p = path.at(i);
        return Vec3(route.origin) +
               Vec3(p.at(0).get<float>(), p.at(1).get<float>(), p.at(2).get<float>());
    };
    for (std::size_t i = 1; i < path.size(); ++i) {
        auto a = point(i - 1);
        auto b = point(i);
        if (a == b)
            continue;
        body::CandidateSet candidates;
        body::WorkBudget budget;
        ASSERT_EQ(body::GatherCandidates(view,
                                         {glm::min(a, b) - Vec3(.42f, .02f, .42f),
                                          glm::max(a, b) + Vec3(.42f, 2.72f, .42f)},
                                         candidates,
                                         budget),
                  body::SweepFault::None);
        for (int direction = 0; direction < 2; ++direction) {
            body::SweepMotion motion;
            for (int axis = 0; axis < 3; ++axis) {
                const auto index = static_cast<std::size_t>(axis);
                const auto start = std::llround(a[axis] * 1000.);
                motion.start.position_mm[index] = start;
                motion.delta_mm[index] =
                    static_cast<std::int32_t>(std::llround(b[axis] * 1000.) - start);
            }
            body::CastResult result;
            ASSERT_EQ(body::RelativeCast(shapes, motion, candidates.view(), budget, result),
                      body::SweepFault::None);
            ASSERT_FALSE(result.hit()) << "segment " << i << " direction " << direction;
            std::swap(a, b);
        }
    }
}

} // namespace CaveFixture
