#include "LandLook.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <type_traits>

namespace Luminumbra::World::Look {
namespace {

constexpr float kFar = std::numeric_limits<float>::infinity();
constexpr float kSightStep = 4.0f;
constexpr std::array<std::pair<int, int>, 4> kSides{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};

struct Look {
    const Grid& g;
    const Params& p;
    std::size_t total;

    explicit Look(const Grid& grid, const Params& params)
        : g(grid)
        , p(params)
        , total(grid.cells.size()) {}

    std::size_t index(int x, int z) const {
        return static_cast<std::size_t>(z) * static_cast<std::size_t>(g.side) +
               static_cast<std::size_t>(x);
    }
    bool inside(int x, int z) const {
        return x >= 0 && z >= 0 && x < g.side && z < g.side;
    }
    bool walkable(const Cell& c) const {
        return c.wet == Wet::None && c.slope <= p.walk_degrees;
    }

    // Height of the ground at a cell position, interpolated between the four cells around it.
    std::optional<float> ground(float x, float z) const {
        const float gx = (x - g.origin_x) / g.pitch, gz = (z - g.origin_z) / g.pitch;
        const int x0 = static_cast<int>(std::floor(gx)), z0 = static_cast<int>(std::floor(gz));
        if (!inside(x0, z0) || !inside(x0 + 1, z0 + 1))
            return std::nullopt;
        const float fx = gx - static_cast<float>(x0), fz = gz - static_cast<float>(z0);
        const float a = std::lerp(g.at(x0, z0).height, g.at(x0 + 1, z0).height, fx);
        const float b = std::lerp(g.at(x0, z0 + 1).height, g.at(x0 + 1, z0 + 1).height, fx);
        return std::lerp(a, b, fz);
    }

    // Height over the lowest ground within the window around each cell. Near the edge the
    // window is cut, which can only understate the rise.
    std::vector<float> rise() const {
        const int k = static_cast<int>(std::lround(p.rise_window_m / g.pitch));
        std::vector<float> lowest(total, kFar), result(total);
        for (int z = 0; z < g.side; ++z) {
            for (int x = 0; x < g.side; ++x) {
                float low = kFar;
                for (int dx = std::max(0, x - k); dx <= std::min(g.side - 1, x + k); ++dx)
                    low = std::min(low, g.at(dx, z).height);
                lowest[index(x, z)] = low;
            }
        }
        for (int z = 0; z < g.side; ++z) {
            for (int x = 0; x < g.side; ++x) {
                float low = kFar;
                for (int dz = std::max(0, z - k); dz <= std::min(g.side - 1, z + k); ++dz)
                    low = std::min(low, lowest[index(x, dz)]);
                result[index(x, z)] = g.at(x, z).height - low;
            }
        }
        return result;
    }

    // Whether a body can walk the straight edge between two neighbouring cells: both cells dry
    // and walkable, no rise or fall between them steeper than the walkable slope over the length
    // of the edge, no step between two probes along a straight edge steeper than that slope over
    // the probe length (a riser, wall or gorge narrower than a cell leaves both cell faces gentle
    // and both centres close in height), and no water across the edge (a river narrower than a
    // cell leaves both cells dry).
    bool edge_ok(int x, int z, int nx, int nz) const {
        const Cell& a = g.at(x, z);
        const Cell& b = g.at(nx, nz);
        if (!walkable(a) || !walkable(b))
            return false;
        const bool diagonal = nx != x && nz != z;
        const float length = g.pitch * (diagonal ? 1.41421356f : 1.0f);
        const float steepest = std::tan(p.walk_degrees * 0.017453293f);
        if (std::abs(b.height - a.height) > steepest * length)
            return false;
        if (diagonal)
            return true; // the two sides of its corner are tested by the caller
        const float step =
            nx != x ? (nx > x ? a.step_east : b.step_east) : (nz > z ? a.step_south : b.step_south);
        if (step > steepest * g.probe_m)
            return false;
        if (nx != x)
            return !(nx > x ? a.water_east : b.water_east);
        return !(nz > z ? a.water_south : b.water_south);
    }

    // Walking distance in metres from the start over ground a body may stand on.
    std::vector<float> walk() const {
        std::vector<float> dist(total, kFar);
        std::optional<std::pair<int, int>> from;
        for (int r = 0; r <= 3 && !from; ++r) {
            for (int dz = -r; dz <= r && !from; ++dz) {
                for (int dx = -r; dx <= r && !from; ++dx) {
                    const int x = g.start_x + dx, z = g.start_z + dz;
                    if (inside(x, z) && walkable(g.at(x, z)))
                        from = std::pair(x, z);
                }
            }
        }
        if (!from)
            return dist;
        using Item = std::pair<float, std::size_t>;
        std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
        dist[index(from->first, from->second)] = 0;
        open.push({0, index(from->first, from->second)});
        while (!open.empty()) {
            const auto [d, at] = open.top();
            open.pop();
            if (d > dist[at])
                continue;
            const int x = static_cast<int>(at % static_cast<std::size_t>(g.side));
            const int z = static_cast<int>(at / static_cast<std::size_t>(g.side));
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = x + dx, nz = z + dz;
                    if ((dx == 0 && dz == 0) || !inside(nx, nz) || !edge_ok(x, z, nx, nz))
                        continue;
                    // A diagonal step may not cut a corner: both ways round it must be walkable.
                    if (dx != 0 && dz != 0 &&
                        (!edge_ok(x, z, x + dx, z) || !edge_ok(x + dx, z, nx, nz) ||
                         !edge_ok(x, z, x, z + dz) || !edge_ok(x, z + dz, nx, nz)))
                        continue;
                    const float next = d + g.pitch * (dx != 0 && dz != 0 ? 1.41421356f : 1.0f);
                    if (next < dist[index(nx, nz)]) {
                        dist[index(nx, nz)] = next;
                        open.push({next, index(nx, nz)});
                    }
                }
            }
        }
        return dist;
    }

    // Whether a line from the eye to a point is clear of the ground between them.
    bool clear(float eye_x, float eye_y, float eye_z, float to_x, float to_y, float to_z) const {
        const float length = std::hypot(to_x - eye_x, to_z - eye_z);
        const int steps = std::max(1, static_cast<int>(length / kSightStep));
        // The last metres belong to the thing looked at, not to what stands before it.
        const int stop = std::max(1, steps - static_cast<int>(2 * g.pitch / kSightStep));
        for (int i = 1; i < stop; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            const auto h = ground(eye_x + (to_x - eye_x) * t, eye_z + (to_z - eye_z) * t);
            if (!h)
                return true;
            if (*h > eye_y + (to_y - eye_y) * t)
                return false;
        }
        return true;
    }
};

struct Massif {
    std::size_t cells = 0;
    std::size_t top = 0;
    float approach = kFar;
};

// Neighbours within a square radius, one watercourse when the gap between cells is small.
template<class Visit>
void Around(int x, int z, int radius, int side, Visit&& visit) {
    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const int nx = x + dx, nz = z + dz;
            if ((dx != 0 || dz != 0) && nx >= 0 && nz >= 0 && nx < side && nz < side)
                visit(nx, nz);
        }
    }
}

} // namespace

nlohmann::json Measure(const Grid& grid, const Params& params) {
    Look look(grid, params);
    const int side = grid.side;
    const auto at = [&](std::size_t i) -> const Cell& {
        return grid.cells[i];
    };
    const auto cell_x = [&](std::size_t i) {
        return static_cast<int>(i % static_cast<std::size_t>(side));
    };
    const auto cell_z = [&](std::size_t i) {
        return static_cast<int>(i / static_cast<std::size_t>(side));
    };

    std::size_t walkable = 0, calm = 0, steep = 0, wet = 0, rivers = 0, land = 0, towers = 0;
    for (const auto& c : grid.cells) {
        wet += c.wet != Wet::None;
        rivers += c.wet == Wet::River;
        if (c.wet != Wet::None)
            continue;
        ++land;
        walkable += c.slope <= params.walk_degrees;
        calm += c.slope <= params.calm_degrees;
        steep += c.slope > params.walk_degrees;
    }

    const auto rises = look.rise();
    float relief = 0;
    std::vector<float> land_rises;
    for (std::size_t i = 0; i < look.total; ++i) {
        relief = std::max(relief, rises[i]);
        if (at(i).wet == Wet::None) {
            land_rises.push_back(rises[i]);
            towers += rises[i] >= params.landmark_rise_m;
        }
    }
    std::sort(land_rises.begin(), land_rises.end());
    const float rise_p95 = land_rises.empty() ? 0 : land_rises[(land_rises.size() - 1) * 95 / 100];

    const auto dist = look.walk();
    std::size_t reached = 0;
    for (std::size_t i = 0; i < look.total; ++i)
        reached += dist[i] < kFar;

    const auto& start = grid.at(grid.start_x, grid.start_z);
    const float eye_x = grid.world_x(grid.start_x), eye_z = grid.world_z(grid.start_z);
    const float eye_y = start.height + params.eye_m;

    // Landmarks: bodies of ground that stand at least the landmark rise over their surroundings.
    std::vector<int> label(look.total, -1);
    std::vector<Massif> massifs;
    for (std::size_t first = 0; first < look.total; ++first) {
        if (label[first] >= 0 || rises[first] < params.landmark_rise_m)
            continue;
        const int id = static_cast<int>(massifs.size());
        Massif body;
        body.top = first;
        std::vector<std::size_t> stack{first};
        label[first] = id;
        while (!stack.empty()) {
            const auto i = stack.back();
            stack.pop_back();
            ++body.cells;
            if (at(i).height > at(body.top).height)
                body.top = i;
            const int x = cell_x(i), z = cell_z(i);
            for (const auto& [dx, dz] : kSides) {
                const int nx = x + dx, nz = z + dz;
                if (look.inside(nx, nz) && label[look.index(nx, nz)] < 0 &&
                    rises[look.index(nx, nz)] >= params.landmark_rise_m) {
                    label[look.index(nx, nz)] = id;
                    stack.push_back(look.index(nx, nz));
                }
            }
        }
        massifs.push_back(body);
    }
    const int approach = static_cast<int>(std::ceil(params.approach_m / grid.pitch));
    for (std::size_t i = 0; i < look.total; ++i) {
        if (label[i] < 0)
            continue;
        auto& body = massifs[static_cast<std::size_t>(label[i])];
        for (int dz = -approach; dz <= approach; ++dz) {
            for (int dx = -approach; dx <= approach; ++dx) {
                const int nx = cell_x(i) + dx, nz = cell_z(i) + dz;
                if (look.inside(nx, nz))
                    body.approach = std::min(body.approach, dist[look.index(nx, nz)]);
            }
        }
    }
    bool in_reach = false, seen = false;
    nlohmann::json landmark = nullptr;
    float landmark_path = -1;
    for (const auto& body : massifs) {
        if (static_cast<int>(body.cells) < params.landmark_min_cells)
            continue;
        const auto& top = at(body.top);
        const float top_x = grid.world_x(cell_x(body.top)), top_z = grid.world_z(cell_z(body.top));
        if (!look.clear(eye_x, eye_y, eye_z, top_x, top.height, top_z))
            continue;
        seen = true;
        const bool fits = body.approach >= params.path_min_m && body.approach <= params.path_max_m;
        // The landmark that fits wins. Otherwise the nearest one that can be walked to.
        const bool better = landmark.is_null() || (fits && !in_reach) ||
                            (fits == in_reach && body.approach < landmark_path);
        if (body.approach < kFar && better) {
            in_reach = in_reach || fits;
            landmark_path = body.approach;
            landmark = {{"x", top_x},
                        {"y", top.height},
                        {"z", top_z},
                        {"rise_m", rises[body.top]},
                        {"path_m", body.approach}};
        }
    }

    // Open sight lines at eye height around the start.
    int open = 0;
    for (int a = 0; a < params.sight_azimuths; ++a) {
        const float angle =
            6.2831853f * static_cast<float>(a) / static_cast<float>(params.sight_azimuths);
        bool clear = true;
        for (float d = kSightStep; d <= params.sight_range_m && clear; d += kSightStep) {
            const auto h = look.ground(eye_x + std::cos(angle) * d, eye_z + std::sin(angle) * d);
            clear = !h || *h <= eye_y;
        }
        open += clear;
    }

    // One watercourse: the largest group of river cells with small gaps between them.
    const int reach = params.river_gap_cells + 1;
    std::vector<int> group(look.total, -1);
    std::vector<std::vector<std::size_t>> courses;
    for (std::size_t first = 0; first < look.total; ++first) {
        if (group[first] >= 0 || at(first).wet != Wet::River)
            continue;
        const int id = static_cast<int>(courses.size());
        courses.emplace_back();
        std::vector<std::size_t> stack{first};
        group[first] = id;
        while (!stack.empty()) {
            const auto i = stack.back();
            stack.pop_back();
            courses[static_cast<std::size_t>(id)].push_back(i);
            Around(cell_x(i), cell_z(i), reach, side, [&](int nx, int nz) {
                const auto n = look.index(nx, nz);
                if (group[n] < 0 && at(n).wet == Wet::River) {
                    group[n] = id;
                    stack.push_back(n);
                }
            });
        }
    }
    const std::vector<std::size_t>* course = nullptr;
    for (const auto& found : courses) {
        if (!course || found.size() > course->size())
            course = &found;
    }
    float course_m = 0, course_drop = 0;
    int falls_on_course = 0;
    std::string source = "none";
    if (course) {
        // The longest way along the course: from any cell to the farthest, then from there.
        const auto sweep = [&](std::size_t from) {
            std::vector<float> d(look.total, kFar);
            using Item = std::pair<float, std::size_t>;
            std::priority_queue<Item, std::vector<Item>, std::greater<>> queue;
            d[from] = 0;
            queue.push({0, from});
            while (!queue.empty()) {
                const auto [at_d, i] = queue.top();
                queue.pop();
                if (at_d > d[i])
                    continue;
                Around(cell_x(i), cell_z(i), reach, side, [&](int nx, int nz) {
                    const auto n = look.index(nx, nz);
                    if (group[n] != group[from])
                        return;
                    const float step = grid.pitch * std::hypot(static_cast<float>(nx - cell_x(i)),
                                                               static_cast<float>(nz - cell_z(i)));
                    if (at_d + step < d[n]) {
                        d[n] = at_d + step;
                        queue.push({d[n], n});
                    }
                });
            }
            std::size_t last = from;
            for (const auto i : *course) {
                if (d[i] < kFar && d[i] > d[last])
                    last = i;
            }
            return std::pair(last, d[last]);
        };
        const auto first = sweep(course->front());
        course_m = sweep(first.first).second;

        std::size_t high = course->front();
        float low_level = kFar, high_level = -kFar;
        for (const auto i : *course) {
            low_level = std::min(low_level, at(i).level);
            high_level = std::max(high_level, at(i).level);
            if (at(i).level > at(high).level)
                high = i;
        }
        course_drop = high_level - low_level;
        // A fall is a step of the water surface between neighbouring cells of the course.
        std::vector<std::pair<float, float>> crests;
        for (const auto i : *course) {
            bool step = false;
            Around(cell_x(i), cell_z(i), 1, side, [&](int nx, int nz) {
                const auto n = look.index(nx, nz);
                step = step ||
                       (group[n] == group[i] && at(i).level - at(n).level >= params.fall_drop_m);
            });
            if (!step)
                continue;
            const float x = grid.world_x(cell_x(i)), z = grid.world_z(cell_z(i));
            if (std::none_of(crests.begin(), crests.end(), [&](const auto& crest) {
                    return std::hypot(crest.first - x, crest.second - z) < params.fall_cluster_m;
                }))
                crests.emplace_back(x, z);
        }
        falls_on_course = static_cast<int>(crests.size());
        // A real source is a lake at the high end of the course. A high end on the window edge
        // only says the river runs in from beyond the window: its source is not shown, so it is
        // named "edge" and does not count as a source. Any other bare end is "none".
        const int lake_cells = static_cast<int>(std::ceil(params.source_reach_m / grid.pitch));
        const int hx = cell_x(high), hz = cell_z(high);
        for (int dz = -lake_cells; dz <= lake_cells; ++dz) {
            for (int dx = -lake_cells; dx <= lake_cells; ++dx) {
                const int nx = hx + dx, nz = hz + dz;
                if (look.inside(nx, nz) && at(look.index(nx, nz)).wet == Wet::Lake &&
                    std::abs(at(look.index(nx, nz)).level - at(high).level) <= 3.0f)
                    source = "lake";
            }
        }
        if (source == "none" && (hx <= 1 || hz <= 1 || hx >= side - 2 || hz >= side - 2))
            source = "edge";
    }

    const auto share = [&](std::size_t part, std::size_t of) {
        return of ? static_cast<double>(part) / static_cast<double>(of) : 0.0;
    };
    return {{"relief_m", relief},
            {"rise_p95_m", rise_p95},
            {"tower_share", share(towers, land)},
            {"walkable_share", share(walkable, land)},
            {"calm_share", share(calm, land)},
            {"steep_share", share(steep, land)},
            {"water_share", share(wet, look.total)},
            {"river_share", share(rivers, look.total)},
            {"reach_share", share(reached, walkable)},
            {"sight_open", static_cast<double>(open) / static_cast<double>(params.sight_azimuths)},
            {"start_rise_m", rises[look.index(grid.start_x, grid.start_z)]},
            {"landmark_seen", seen},
            {"landmark_in_reach", in_reach},
            {"landmark_path_m", landmark_path},
            {"river_continuity", course ? share(course->size(), rivers) : 0.0},
            {"course_m", course_m},
            {"course_drop_m", course_drop},
            {"falls_on_course", falls_on_course},
            {"has_source", source == "lake"},
            {"source_kind", source},
            {"start", {{"x", eye_x}, {"y", start.height}, {"z", eye_z}}},
            {"landmark", landmark}};
}

Params ParamsFrom(const nlohmann::json& measure) {
    if (measure.contains("walk_degrees"))
        throw std::invalid_argument("walk_degrees comes from kPlayerMaxSlopeDegrees, not a file");
    Params p;
    const auto number = [&](const char* key, auto& field) {
        if (measure.contains(key))
            field = measure.at(key).get<std::decay_t<decltype(field)>>();
    };
    number("rise_window_m", p.rise_window_m);
    number("calm_degrees", p.calm_degrees);
    number("landmark_rise_m", p.landmark_rise_m);
    number("landmark_min_cells", p.landmark_min_cells);
    number("approach_m", p.approach_m);
    number("path_min_m", p.path_min_m);
    number("path_max_m", p.path_max_m);
    number("eye_m", p.eye_m);
    number("sight_range_m", p.sight_range_m);
    number("sight_azimuths", p.sight_azimuths);
    number("river_gap_cells", p.river_gap_cells);
    number("fall_drop_m", p.fall_drop_m);
    number("fall_cluster_m", p.fall_cluster_m);
    number("source_reach_m", p.source_reach_m);
    return p;
}

std::vector<std::string> Violations(const nlohmann::json& row, const nlohmann::json& limits) {
    std::vector<std::string> broken;
    for (const auto& [metric, bound] : limits.items()) {
        if (!row.contains(metric) || !(row.at(metric).is_number() || row.at(metric).is_boolean())) {
            broken.push_back(metric + " missing");
            continue;
        }
        const double value = row.at(metric).is_boolean() ? (row.at(metric).get<bool>() ? 1.0 : 0.0)
                                                         : row.at(metric).get<double>();
        const auto say = [&](const char* edge, double limit) {
            std::ostringstream text;
            text << metric << ' ' << edge << ' ' << limit << " got " << value;
            broken.push_back(text.str());
        };
        if (bound.contains("min") && !(value >= bound.at("min").get<double>()))
            say("min", bound.at("min").get<double>());
        if (bound.contains("max") && !(value <= bound.at("max").get<double>()))
            say("max", bound.at("max").get<double>());
    }
    return broken;
}

std::vector<std::string> RowsViolate(const std::vector<nlohmann::json>& rows,
                                     const nlohmann::json& preset_limits) {
    std::vector<std::string> broken;
    if (rows.empty())
        return {"no rows"};
    const nlohmann::json every = preset_limits.value("limits", nlohmann::json::object());
    const nlohmann::json spawn_limits =
        preset_limits.value("spawn_limits", nlohmann::json::object());
    const nlohmann::json far_limits =
        preset_limits.value("far_start_limits", nlohmann::json::object());

    std::vector<const nlohmann::json*> spawns, far_starts;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::string kind = rows[i].value("start_kind", std::string());
        if (kind == "spawn")
            spawns.push_back(&rows[i]);
        else if (kind == "far")
            far_starts.push_back(&rows[i]);
        else
            broken.push_back("row " + std::to_string(i) + ": start_kind missing or unknown");
        for (const auto& text : Violations(rows[i], every))
            broken.push_back("row " + std::to_string(i) + ": " + text);
    }

    // Every real spawn must pass on its own: one failing spawn is a start a player gets.
    if (!spawn_limits.empty() && spawns.empty())
        broken.push_back("no spawn rows");
    for (const auto* row : spawns) {
        for (const auto& text : Violations(*row, spawn_limits)) {
            broken.push_back("spawn seed " +
                             (row->contains("seed") ? row->at("seed").dump() : "?") + ": " + text);
        }
    }

    // Far starts are invented, so they are a separate share and named as such.
    if (!far_limits.empty() && far_starts.empty())
        broken.push_back("far start limits need far starts, none found");
    for (const auto& [metric, bound] : far_limits.items()) {
        if (far_starts.empty())
            break;
        std::size_t met = 0;
        nlohmann::json one;
        one[metric] = bound;
        for (const auto* row : far_starts)
            met += Violations(*row, one).empty();
        const double have = static_cast<double>(met) / static_cast<double>(far_starts.size());
        if (have < bound.at("share").get<double>()) {
            std::ostringstream text;
            text << "far start " << metric << " met by " << have << " of " << far_starts.size()
                 << " far starts, needs " << bound.at("share").get<double>();
            broken.push_back(text.str());
        }
    }
    return broken;
}

} // namespace Luminumbra::World::Look
