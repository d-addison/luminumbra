#include "CaveRouteInternal.h"

#include "TerrainCollision.h"
#include "body/BodyMotion.h"
#include "systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <utility>

namespace Luminumbra::World::Caves {
namespace {
namespace body = ::luminumbra::body;
constexpr int kSide = kCaveWindowMetres * 2;
constexpr float kStep = body::kLayerStepMm / 1000.f;
constexpr float kHeight = kCaveClearanceMm / 1000.f;
constexpr float kMargin = 0.02f;
constexpr auto kNone = std::numeric_limits<std::size_t>::max();

struct Water {
    float bed = 0;
    float level = 0;
    bool wet(float low, float high) const {
        return level > bed + 0.05f && low < level - 0.05f && high >= bed;
    }
};

// A half-metre grid aligns with even the finest live water cells. Test the
// entire vertical interval against every overlapping cell, including a thin
// water layer partway up the capsule. Respect live drains and buried dry air.
class WaterCheck {
public:
    explicit WaterCheck(const Snapshot& snapshot)
        : source_(snapshot) {}

    bool dry(Vec3 a, Vec3 b, float crossing) {
        const auto low = glm::min(a, b) - Vec3(source_.origin);
        const auto high = glm::max(a, b) - Vec3(source_.origin);
        const float bottom = std::min(a.y, b.y);
        const float top = crossing + kHeight;
        for (int z = static_cast<int>(low.z * 2) - 1; z <= static_cast<int>(high.z * 2); ++z) {
            for (int x = static_cast<int>(low.x * 2) - 1; x <= static_cast<int>(high.x * 2); ++x) {
                if (!dryCell(x, z, bottom, top))
                    return false;
            }
        }
        return true;
    }

private:
    bool dryCell(int ix, int iz, float low, float high) {
        const auto index = static_cast<std::size_t>(iz * kSide + ix);
        const float x = static_cast<float>(source_.origin.x) + static_cast<float>(ix) * kCavePitch;
        const float z = static_cast<float>(source_.origin.z) + static_cast<float>(iz) * kCavePitch;
        bool live = false;
        for (const auto& grid : source_.water) {
            if (grid.x != body::detail::ChunkOf(x) || grid.z != body::detail::ChunkOf(z))
                continue;
            live = true;
            const auto cell = [&](float p, int c) {
                return static_cast<int>((p - static_cast<float>(c * 16)) *
                                        static_cast<float>(grid.side) / 16);
            };
            const auto i = static_cast<std::size_t>(cell(z, grid.z) * grid.side + cell(x, grid.x));
            const float bed = static_cast<float>(grid.bed[i]) / 1000;
            const float depth = static_cast<float>(grid.depth[i]) / 1000;
            if (depth < 0 || Water{bed, bed + depth}.wet(low, high))
                return false;
        }
        if (live)
            return true;
        if (!known_[index]) {
            generated_[index] = {source_.sampler->GetTerrainHeightAt(x, z),
                                 source_.sampler->WaterLevelAt(x, z)};
            known_[index] = true;
        }
        const auto water = generated_[index];
        return std::isfinite(water.bed) && std::isfinite(water.level) && !water.wet(low, high);
    }

    const Snapshot& source_;
    std::array<Water, kSide * kSide> generated_{};
    std::array<bool, kSide * kSide> known_{};
};

body::SweepShapeSet Standing() {
    body::SweepShapeSet set;
    set.count = 1;
    auto& capsule = set.shapes.front();
    capsule.radius = std::lround(kCaveRadius * 1000);
    capsule.a = {0, capsule.radius, 0};
    capsule.b = {0, kCaveClearanceMm - capsule.radius, 0};
    return set;
}

body::SweepPose Pose(Vec3 p) {
    return {{{std::llround(p.x * 1000.), std::llround(p.y * 1000.), std::llround(p.z * 1000.)}}, 0};
}

struct Sweep {
    body::CandidateSet candidates;
    body::WorkBudget work;
    body::SweepShapeSet capsule = Standing();
    body::CastResult result;

    bool gather(const Snapshot& s, Vec3 a, Vec3 b, float top) {
        const Vec3 pad{kCaveRadius + kMargin, kMargin, kCaveRadius + kMargin};
        auto hi = glm::max(a, b) + pad;
        hi.y = top + kHeight + kMargin;
        return body::GatherCandidates(s.view, {glm::min(a, b) - pad, hi}, candidates, work) ==
               body::SweepFault::None;
    }

    bool clearAt(Vec3 p) const {
        body::SweepFault fault{};
        const auto gap = body::Separation(capsule, Pose(p), candidates.view(), 0, fault);
        return fault == body::SweepFault::None && gap > body::kContactGapMm;
    }

    bool cast(Vec3 a, Vec3 b) {
        body::SweepMotion motion;
        motion.start = Pose(a);
        const auto end = Pose(b);
        for (std::size_t axis = 0; axis < 3; ++axis)
            motion.delta_mm[axis] =
                static_cast<std::int32_t>(end.position_mm[axis] - motion.start.position_mm[axis]);
        // All casts refer to the same frozen instant, even for a moving solid.
        motion.window_end = 0;
        return body::RelativeCast(capsule, motion, candidates.view(), work, result) ==
               body::SweepFault::None;
    }

    bool clearBoth(Vec3 a, Vec3 b) {
        return a == b || (cast(a, b) && !result.hit() && cast(b, a) && !result.hit());
    }
};

bool Walkable(const body::SupportSample& sample) {
    return sample.status == body::SupportStatus::Supported &&
           sample.id.kind == body::GeometryKind::TerrainFace &&
           sample.normal.y >= std::cos(glm::radians(kPlayerMaxSlopeDegrees));
}

// For pristine terrain also reject disagreements with the continuous
// cave field along the spine. Edited columns use their authoritative SDF
// crossings from BuildTerrainLayers for both support and clearance.
bool Air(const Snapshot& s, Vec3 p) {
    const IVec2 column{body::detail::ChunkOf(p.x), body::detail::ChunkOf(p.z)};
    if (std::find(s.edited.begin(), s.edited.end(), column) != s.edited.end())
        return true;
    const float h = s.sampler->GetTerrainHeightAt(p.x, p.z);
    for (float dy = kCavePitch; dy < kHeight; dy += kCavePitch) {
        const float density = s.sampler->get_density_at_from_precalculated(p + Vec3(0, dy, 0), h);
        if (!std::isfinite(density) || density < 0)
            return false;
    }
    return true;
}

// A round foot rests higher on a ramp than a point probe. Find a separated
// pose, then cast down to require a walkable contact under the actual foot.
bool Stand(const Snapshot& s, CaveNode& node) {
    Sweep sweep;
    constexpr float maxLift = 0.3f;
    if (!sweep.gather(s, node.floor, node.floor, node.floor.y + maxLift))
        return false;
    auto p = node.floor;
    p.y += kMargin + kCaveRadius * (1 / node.normal.y - 1);
    for (int attempt = 0; !sweep.clearAt(p); ++attempt) {
        if (attempt >= 12 || p.y > node.floor.y + maxLift)
            return false;
        p.y += 0.025f;
    }
    if (p.y > node.floor.y + maxLift ||
        p.y + kHeight > static_cast<float>(s.origin.y + kCaveWindowMetres) || !Air(s, p) ||
        !sweep.cast(p, node.floor - Vec3(0, kMargin, 0)) || !sweep.result.hit())
        return false;
    const auto& hit = sweep.result.hits.front();
    if (hit.target.kind != body::CandidateKind::Triangle || !body::WalkableTerrain(hit.normal))
        return false;
    node.feet_y = static_cast<float>(Pose(p).position_mm[1]) / 1000.f;
    return true;
}

bool Cross(
    const Snapshot& s, WaterCheck& water, const CaveNode& a, const CaveNode& b, CaveEdge& edge) {
    auto from = a.floor;
    auto to = b.floor;
    from.y = a.feet_y;
    to.y = b.feet_y;
    const float top = std::max(from.y, to.y);
    if (top - std::min(from.y, to.y) > kStep ||
        std::abs(a.floor.y - b.floor.y) >
            kCavePitch * std::tan(glm::radians(kPlayerMaxSlopeDegrees)) ||
        !water.dry(a.floor, b.floor, top))
        return false;
    const auto mid = (a.floor + b.floor) * 0.5f;
    const auto support = body::SampleSupport(s.view, mid, kStep);
    if (!Walkable(support) || std::abs(support.point.y - mid.y) > kStep * 0.5f)
        return false;
    Sweep sweep;
    if (!sweep.gather(s, a.floor, b.floor, top))
        return false;
    const Vec3 up{from.x, top, from.z};
    const Vec3 over{to.x, top, to.z};
    if (!sweep.clearAt(up) || !sweep.clearAt(over) || !sweep.clearBoth(from, up) ||
        !sweep.clearBoth(up, over) || !sweep.clearBoth(over, to))
        return false;
    edge.crossing_y = top;
    return true;
}

struct Vertex {
    CaveNode node;
    int cell = 0;
    bool exit = false;
    bool checked = false;
    bool blocked = false;
    std::size_t parent = kNone;
    int distance = 0;
    std::vector<std::size_t> rejected{};
};

// Use the actual downward-facing SDF crossings, including edited rock.
// A deep open funnel with no underside cannot be the goal of a cave walk.
bool Roof(const body::ViewColumn& column, Vec3 p, float top) {
    const int x = static_cast<int>(p.x - static_cast<float>(column.x * 16));
    const int z = static_cast<int>(p.z - static_cast<float>(column.z * 16));
    return !body::detail::VisitTerrain(column, x, z, [&](const body::Triangle& t) {
        const auto ab = t.b - t.a;
        const auto ac = t.c - t.a;
        const auto n = glm::cross(ab, ac);
        if (n.y >= 0)
            return true;
        const auto rel = p - t.a;
        const float u = rel.z * ac.x - rel.x * ac.z;
        const float v = ab.z * rel.x - ab.x * rel.z;
        if (u > 0 || v > 0 || u + v < n.y)
            return true;
        const float y = t.a.y + (u * ab.y + v * ac.y) / n.y;
        return y < p.y + kHeight || y > top;
    });
}

// Cast from inside the independently cleared socket capsule. Only visit the
// cells along a cardinal ray. A wall must be within two metres of the socket.
struct Contact {
    float distance;
    Vec3 point{}, normal{};

    void probe(const Snapshot& snapshot, Vec3 start, Vec3 direction) {
        const auto base = Vec3(snapshot.origin);
        for (int i = 0; i <= (direction.y == 0 ? 4 : 0); ++i) {
            const auto p = start + direction * (kCavePitch * static_cast<float>(i));
            if (p.x < base.x || p.z < base.z || p.x >= base.x + kCaveWindowMetres ||
                p.z >= base.z + kCaveWindowMetres)
                break;
            const auto* column = body::detail::FindColumn(
                snapshot.view, body::detail::ChunkOf(p.x), body::detail::ChunkOf(p.z));
            if (!column)
                break;
            const int x = static_cast<int>(p.x - static_cast<float>(column->x * 16));
            const int z = static_cast<int>(p.z - static_cast<float>(column->z * 16));
            body::detail::VisitTerrain(*column, x, z, [&](const body::Triangle& tri) {
                const auto a = tri.b - tri.a;
                const auto b = tri.c - tri.a;
                const auto h = glm::cross(direction, b);
                const float det = glm::dot(a, h);
                if (det <= 0)
                    return true;
                const auto offset = start - tri.a;
                const auto q = glm::cross(offset, a);
                const float u = glm::dot(offset, h);
                const float v = glm::dot(direction, q);
                const float t = glm::dot(b, q) / det;
                if (u >= 0 && v >= 0 && u + v <= det && t > 0 && t < distance) {
                    distance = t;
                    point = start + direction * t;
                    normal = glm::normalize(glm::cross(a, b));
                }
                return true;
            });
        }
    }
};

void Mounts(const Snapshot& snapshot, CaveRoute& route) {
    for (std::size_t i = 0; i < route.sockets.size(); ++i) {
        const auto& socket = route.sockets[i];
        const auto add = [&](CaveRole role, Vec3 p, Vec3 y) {
            const auto ref = std::abs(y.z) > .95f ? Vec3(1, 0, 0) : Vec3(0, 0, 1);
            const auto x = glm::normalize(glm::cross(y, ref));
            route.mounts.push_back({i, role, p, x, y, glm::cross(x, y)});
        };
        add(CaveRole::Floor, socket.floor, socket.normal);
        const auto start = socket.floor + Vec3(0, kHeight * .5f, 0);
        Contact roof{static_cast<float>(snapshot.origin.y + kCaveWindowMetres) - start.y};
        roof.probe(snapshot, start, {0, 1, 0});
        if (roof.normal.y < -.5f)
            add(CaveRole::Ceiling, roof.point, roof.normal);
        Contact wall{2.f};
        for (const auto& d : {Vec3(1, 0, 0), Vec3(-1, 0, 0), Vec3(0, 0, 1), Vec3(0, 0, -1)})
            wall.probe(snapshot, start, d);
        if (glm::length(wall.normal) > 0 && std::abs(wall.normal.y) < .5f)
            add(CaveRole::Wall, wall.point, wall.normal);
    }
}

class Graph {
public:
    explicit Graph(const Snapshot& s)
        : source_(s)
        , water_(s)
        , cells_(kSide * kSide) {}

    void sample() {
        const auto base = Vec3(source_.origin);
        const float top = base.y + kCaveWindowMetres;
        for (int z = 1; z < kSide; ++z) {
            for (int x = 1; x < kSide; ++x) {
                Vec3 p = base + Vec3(static_cast<float>(x) * kCavePitch,
                                     kCaveWindowMetres,
                                     static_cast<float>(z) * kCavePitch);
                const auto* column = body::detail::FindColumn(
                    source_.view, body::detail::ChunkOf(p.x), body::detail::ChunkOf(p.z));
                if (!column)
                    continue;
                bool upper = true;
                // Skip empty half-metre bins using the controller's downward
                // query. Keep separate floors in the same horizontal cell.
                while (p.y >= base.y) {
                    const auto floor = body::SampleSupport(source_.view, p);
                    if (floor.status != body::SupportStatus::Supported || floor.point.y < base.y)
                        break;
                    if (Walkable(floor) && floor.point.y + kHeight <= top) {
                        const bool rim = x == 1 || z == 1 || x == kSide - 1 || z == kSide - 1;
                        const bool roof = Roof(*column, floor.point, top);
                        const bool exit =
                            upper && rim && !roof && exterior(*column, floor.point, top);
                        const int cell = z * kSide + x;
                        cells_[static_cast<std::size_t>(cell)].push_back(vertices_.size());
                        vertices_.push_back({{floor.point, floor.normal, 0, roof}, cell, exit});
                    }
                    upper = false;
                    p.y = std::min(p.y - kCavePitch, floor.point.y - kCavePitch);
                }
            }
        }
    }

    // Cheap support flood first. Remove every failed vertex or edge from
    // the same graph and flood again. Only fully swept paths are published.
    void solve(CaveRoute& route) {
        for (;;) {
            const auto goal = flood();
            if (goal == kNone)
                return;
            std::vector<std::size_t> path;
            for (auto i = goal; i != kNone; i = vertices_[i].parent)
                path.push_back(i);
            std::reverse(path.begin(), path.end());
            bool valid = true;
            for (const auto i : path) {
                auto& v = vertices_[i];
                if (!v.checked) {
                    v.checked = true;
                    v.blocked = !Stand(source_, v.node) ||
                                !water_.dry(v.node.floor, v.node.floor, v.node.feet_y);
                }
                if (v.blocked)
                    valid = false;
            }
            std::vector<CaveEdge> edges;
            for (std::size_t i = 1; i < path.size(); ++i) {
                const auto a = path[i - 1];
                const auto b = path[i];
                if (vertices_[a].blocked || vertices_[b].blocked)
                    continue;
                const auto key = std::minmax(a, b);
                auto [it, inserted] = edges_.try_emplace(key);
                if (inserted)
                    it->second.clear = Cross(
                        source_, water_, vertices_[a].node, vertices_[b].node, it->second.edge);
                if (!it->second.clear) {
                    vertices_[a].rejected.push_back(b);
                    vertices_[b].rejected.push_back(a);
                    valid = false;
                }
                edges.push_back(it->second.edge);
            }
            if (valid) {
                route.access = CaveAccess::Walkable;
                for (const auto i : path)
                    route.nodes.push_back(vertices_[i].node);
                route.edges = std::move(edges);
                sockets(route);
                return;
            }
        }
    }

private:
    void sockets(CaveRoute& route) {
        // Leave the return lane untouched. At half-metre pitch a metre
        // between centres also clears the interior of each cardinal edge.
        for (const auto& v : vertices_) {
            if (!v.node.roofed || v.blocked)
                continue;
            float nearest = std::numeric_limits<float>::max();
            for (const auto& n : route.nodes) {
                const auto d = n.floor - v.node.floor;
                if (n.roofed && std::abs(d.y) <= kStep)
                    nearest = std::min(nearest, d.x * d.x + d.z * d.z);
            }
            if (nearest < 1 || nearest > 4)
                continue;
            const auto overlaps = [&](const CaveNode& n) {
                const auto d = n.floor - v.node.floor;
                return d.x * d.x + d.z * d.z < 1;
            };
            if (std::any_of(route.nodes.begin(), route.nodes.end(), overlaps) ||
                std::any_of(route.sockets.begin(), route.sockets.end(), overlaps))
                continue;
            auto socket = v.node;
            if (Stand(source_, socket) && water_.dry(socket.floor, socket.floor, socket.feet_y))
                route.sockets.push_back(socket);
            if (route.sockets.size() == 32)
                break;
        }
    }

    static bool exterior(const body::ViewColumn& column, Vec3 p, float top) {
        const auto x = static_cast<int>(p.x - static_cast<float>(column.x * 16));
        const auto z = static_cast<int>(p.z - static_cast<float>(column.z * 16));
        const auto surface = body::detail::Height(column, x, z);
        return surface <= top && p.y >= surface - kStep;
    }

    std::size_t flood() {
        std::vector<std::size_t> queue;
        for (std::size_t i = 0; i < vertices_.size(); ++i) {
            auto& v = vertices_[i];
            v.parent = kNone;
            v.distance = 0;
            if (v.exit && !v.blocked)
                queue.push_back(i);
        }
        std::size_t best = kNone;
        for (std::size_t head = 0; head < queue.size(); ++head) {
            const auto i = queue[head];
            const auto& v = vertices_[i];
            if (v.node.roofed &&
                static_cast<float>(v.distance) * kCavePitch * 2 >= kCaveMinimumRoundTrip &&
                (best == kNone || v.distance > vertices_[best].distance))
                best = i;
            for (int delta : {-kSide, -1, 1, kSide}) {
                const auto cell = static_cast<std::size_t>(v.cell + delta);
                if (cell >= cells_.size())
                    continue;
                for (const auto j : cells_[cell]) {
                    auto& next = vertices_[j];
                    if (next.exit || next.blocked || next.parent != kNone ||
                        std::abs(v.node.floor.y - next.node.floor.y) > kStep)
                        continue;
                    if (std::find(v.rejected.begin(), v.rejected.end(), j) != v.rejected.end())
                        continue;
                    next.distance = v.distance + 1;
                    next.parent = i;
                    queue.push_back(j);
                }
            }
        }
        return best;
    }

    struct Link {
        CaveEdge edge;
        bool clear = false;
    };
    const Snapshot& source_;
    WaterCheck water_;
    std::vector<std::vector<std::size_t>> cells_;
    std::vector<Vertex> vertices_;
    std::map<std::pair<std::size_t, std::size_t>, Link> edges_;
};
} // namespace

CaveRoute Derive(const Snapshot& snapshot) {
    CaveRoute route;
    route.origin = snapshot.origin;
    route.seed = snapshot.sampler->get_seed();
    route.terrain = ComputeTerrainParamsHash(snapshot.sampler->get_params(), route.seed);
    route.collision =
        body::HashColumns(std::span(snapshot.view.columns).first(snapshot.view.column_count));
    Graph graph(snapshot);
    graph.sample();
    graph.solve(route);
    Mounts(snapshot, route);
    return route;
}
} // namespace Luminumbra::World::Caves
