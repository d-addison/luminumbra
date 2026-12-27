#include "MountainSurvey.h"

#include "body/BodyMotion.h"
#include "world/StreamingBounds.h"
#include "world/SurfaceWorkBudget.h"
#include "world/TerrainCollision.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <functional>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Luminumbra::World::Mountains {
namespace {
using Json = nlohmann::json;
constexpr int kMaxIntervals = 500;
constexpr int kMaxSizeM = 64000;
constexpr float kRangeContour = 80.0f;
constexpr float kRangeSummit = 110.0f;
constexpr float kRangeSpan = 500.0f;

// Keep worker failures observable. Each lane owns its output slots until the fence.
template<typename Work>
void Parallel(JobSystem& jobs, const Work& work) {
    std::array<std::exception_ptr, kWorkers> errors{};
    std::vector<Job> batch;
    for (std::size_t lane = 0; lane < kWorkers; ++lane) {
        batch.emplace_back([&, lane] {
            try {
                work(lane);
            } catch (...) {
                errors[lane] = std::current_exception();
            }
        });
    }
    jobs.wait(jobs.dispatch_batch(batch));
    for (const auto& error : errors) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
}

Json Distribution(std::vector<float> values) {
    std::sort(values.begin(), values.end());
    const auto percentile = [&](std::size_t percent) {
        return values[(values.size() - 1) * percent / 100];
    };
    return {{"count", values.size()},
            {"min", values.front()},
            {"p05", percentile(5)},
            {"p50", percentile(50)},
            {"p95", percentile(95)},
            {"max", values.back()}};
}

// Non-overlapping kilometre squares. Include shared boundary samples on both sides.
// A map smaller than a kilometre gets one explicitly labelled partial window.
Json Relief(const Grid& grid) {
    // Window boundaries are rational grid indices. Use the requested whole
    // metres so rounding a fractional step cannot drop the final window.
    const auto intervals = grid.side - 1;
    const auto width =
        static_cast<std::size_t>(std::lround(grid.step * static_cast<float>(intervals)));
    const auto windows = std::max<std::size_t>(1, width / 1000);
    const auto begin = [&](std::size_t tile) {
        return (1000 * tile * intervals + width - 1) / width;
    };
    const auto end = [&](std::size_t tile) {
        return std::min(intervals, 1000 * (tile + 1) * intervals / width);
    };
    std::vector<float> values;
    for (std::size_t z = 0; z < windows; ++z) {
        for (std::size_t x = 0; x < windows; ++x) {
            if (begin(z) >= end(z) || begin(x) >= end(x)) {
                continue;
            }
            float low = std::numeric_limits<float>::max();
            float high = std::numeric_limits<float>::lowest();
            for (auto row = begin(z); row <= end(z); ++row) {
                for (auto col = begin(x); col <= end(x); ++col) {
                    const float h = grid.cells[row * grid.side + col].height;
                    low = std::min(low, h);
                    high = std::max(high, h);
                }
            }
            values.push_back(high - low);
        }
    }
    auto stats = values.empty() ? Json{{"count", 0}} : Distribution(std::move(values));
    stats["window_m"] = std::min<std::size_t>(width, 1000);
    return stats;
}

template<typename Visit>
void Neighbors(std::size_t i, std::size_t side, const Visit& visit) {
    if (side == 0) {
        return;
    }
    if (i % side != 0) {
        visit(i - 1);
    }
    if (i % side + 1 < side) {
        visit(i + 1);
    }
    if (i >= side) {
        visit(i - side);
    }
    if (i + side < side * side) {
        visit(i + side);
    }
}

// Visit each dry component once, above a contour or across all dry land.
template<typename Visit>
void Components(const Grid& grid, float contour, const Visit& visit) {
    std::vector<u8> seen(grid.cells.size());
    std::vector<std::size_t> queue;
    const auto add = [&](std::size_t i) {
        const auto& cell = grid.cells[i];
        if (!seen[i] && cell.dry() && cell.height >= contour) {
            queue.push_back(i);
            seen[i] = 1;
        }
    };
    for (std::size_t i = 0; i < seen.size(); ++i) {
        queue.clear();
        add(i);
        if (queue.empty()) {
            continue;
        }
        for (std::size_t j = 0; j < queue.size(); ++j) {
            Neighbors(queue[j], grid.side, add);
        }
        visit(queue);
    }
}

Json Ranges(const Grid& grid) {
    std::vector<u8> markers(grid.cells.size());
    std::size_t count = 0;
    float longest = 0;
    Components(grid, kRangeContour, [&](const auto& component) {
        auto low = grid.point(component.front());
        auto high = low;
        for (const auto index : component) {
            const auto p = grid.point(index);
            low = glm::min(low, p);
            high = glm::max(high, p);
        }
        const float span = std::max(high.x - low.x, high.z - low.z);
        if (span >= kRangeSpan && high.y >= kRangeSummit) {
            ++count;
            markers[component.front()] = 1;
            longest = std::max(longest, span);
        }
    });
    // Two distinct high components joined on dry ground force an intervening
    // dip below the contour. Two islands alone cannot establish a valley.
    bool valley = false;
    Components(grid, SEA_LEVEL, [&](const auto& component) {
        std::size_t ranges = 0;
        for (const auto index : component) {
            ranges += markers[index];
        }
        valley = valley || ranges >= 2;
    });
    return {{"count", count},
            {"separated_by_inland_valley", valley},
            {"longest_span_m", longest},
            {"contour_m", kRangeContour},
            {"min_summit_m", kRangeSummit},
            {"min_span_m", kRangeSpan}};
}

struct Crossing {
    int steps = -1;
    std::size_t from = 0;
    std::size_t to = 0;
    std::size_t reached = 0;
};

Json Position(const Vec3& p) {
    return {{"x", p.x}, {"y", p.y}, {"z", p.z}};
}

// Exact maximum of shortest paths between opposite boundary pairs. A shortest
// path cannot inflate the score by looping or by snaking across flat ground.
Json Connections(const Grid& grid, const std::vector<u8>& walkable, JobSystem& jobs) {
    const auto side = grid.side;
    const auto n = std::min<std::size_t>(side, 8);
    std::vector<std::size_t> starts;
    const auto middle = [=](std::size_t i) {
        return (2 * i + 1) * side / (2 * n);
    };
    for (std::size_t z = 0; z < n; ++z) {
        for (std::size_t x = 0; x < n; ++x) {
            starts.push_back(middle(z) * side + middle(x));
        }
    }

    std::vector<Crossing> crossings(2 * side);
    Parallel(jobs, [&](std::size_t lane) {
        std::vector<int> distance(walkable.size());
        std::vector<std::size_t> queue;
        queue.reserve(walkable.size());
        for (auto k = lane; k < crossings.size(); k += kWorkers) {
            auto& path = crossings[k];
            const bool east = k < side;
            path.from = east ? k * side : k - side;
            if (!walkable[path.from]) {
                continue;
            }
            std::fill(distance.begin(), distance.end(), -1);
            distance[path.from] = 0;
            queue.clear();
            queue.push_back(path.from);
            for (std::size_t j = 0; j < queue.size(); ++j) {
                const auto i = queue[j];
                Neighbors(i, side, [&](std::size_t next) {
                    if (walkable[next] && distance[next] < 0) {
                        distance[next] = distance[i] + 1;
                        queue.push_back(next);
                    }
                });
            }
            for (std::size_t j = 0; j < side; ++j) {
                const auto target = east ? j * side + side - 1 : (side - 1) * side + j;
                if (distance[target] > path.steps) {
                    path.steps = distance[target];
                    path.to = target;
                }
            }
            if (path.steps >= 0) {
                for (const auto start : starts) {
                    path.reached += distance[start] >= 0;
                }
            }
        }
    });
    const auto best =
        std::max_element(crossings.begin(),
                         crossings.end(),
                         [](const Crossing& a, const Crossing& b) { return a.steps < b.steps; });
    Json result = {{"exists", best->steps >= 0},
                   {"length_m", static_cast<float>(std::max(best->steps, 0)) * grid.step},
                   {"starts", starts.size()},
                   {"starts_reaching", best->reached}};
    if (best->steps >= 0) {
        result["from"] = Position(grid.point(best->from));
        result["to"] = Position(grid.point(best->to));
    }
    return result;
}

// Collapse connected level summits to a single representative, including
// terraced peaks. A higher neighbor anywhere on the plateau disqualifies it.
// Highest first; `limit` keeps only that many (the camera and profile want three,
// the landmark measure wants every summit on the map).
std::vector<std::size_t> Summits(const Grid& grid, std::size_t limit) {
    std::vector<u8> seen(grid.cells.size());
    std::vector<std::size_t> queue;
    std::vector<std::size_t> peaks;
    const auto side = grid.side;
    for (std::size_t i = 0; i < seen.size(); ++i) {
        if (seen[i]) {
            continue;
        }
        const float height = grid.cells[i].height;
        queue.clear();
        queue.push_back(i);
        seen[i] = 1;
        bool peak = true;
        for (std::size_t j = 0; j < queue.size(); ++j) {
            const auto x = queue[j] % side;
            const auto z = queue[j] / side;
            for (auto row = z == 0 ? 0 : z - 1; row <= std::min(z + 1, side - 1); ++row) {
                for (auto col = x == 0 ? 0 : x - 1; col <= std::min(x + 1, side - 1); ++col) {
                    const auto next = row * side + col;
                    if (grid.cells[next].height > height) {
                        peak = false;
                    } else if (!seen[next] && grid.cells[next].height == height) {
                        seen[next] = 1;
                        queue.push_back(next);
                    }
                }
            }
        }
        if (peak) {
            peaks.push_back(i);
        }
    }
    std::stable_sort(peaks.begin(), peaks.end(), [&](std::size_t a, std::size_t b) {
        return grid.cells[a].height > grid.cells[b].height;
    });
    if (peaks.size() > limit) {
        peaks.resize(limit);
    }
    return peaks;
}

// Look along the profile from the lower of the two approaches. Raise the
// camera enough to clear intervening terrain and water at grid resolution.
Vec3 Camera(const Grid& grid, std::size_t summit) {
    const auto x = summit % grid.side;
    const auto reach = std::max<std::size_t>(1, static_cast<std::size_t>(320.0f / grid.step));
    const auto left = std::min(x, reach);
    const auto right = std::min(grid.side - 1 - x, reach);
    const auto surface = [&](std::size_t i) {
        return std::max(grid.cells[i].height, grid.cells[i].water);
    };
    const bool west =
        left > right || (left == right && surface(summit - left) < surface(summit + right));
    const auto steps = west ? left : right;
    const auto index = [&](std::size_t k) {
        return west ? summit - k : summit + k;
    };
    auto eye = grid.point(index(steps));
    eye.y = surface(index(steps)) + 12.0f;
    const float top = grid.cells[summit].height;
    for (std::size_t k = 1; k < steps; ++k) {
        const float ratio = static_cast<float>(steps) / static_cast<float>(k);
        eye.y = std::max(eye.y, top + (surface(index(k)) - top) * ratio + 4.0f);
    }
    return eye;
}
constexpr float kPassProminence = 40.0f;
constexpr float kPassRangeSpan = 1500.0f;
constexpr float kLandmarkRelief = 100.0f;
constexpr float kLandmarkNear = 400.0f;
constexpr float kLandmarkFar = 900.0f;
constexpr float kLandmarkLattice = 128.0f;
constexpr float kEyeHeight = 1.7f;

struct Saddle {
    std::size_t cell = 0;
    std::size_t summit = 0; // top of the lower of the two joined regions
    float prominence = 0;
};

// Add cells from the highest down. A cell that joins two regions is their saddle; the
// lower region's top stands `prominence` above it. Only `open` cells ever join.
std::vector<Saddle> Saddles(const Grid& grid, const std::vector<u8>& open, float minimum) {
    const auto count = grid.cells.size();
    const auto height = [&](std::size_t i) {
        return grid.cells[i].height;
    };
    const auto higher = [&](std::size_t a, std::size_t b) {
        return height(a) != height(b) ? height(a) > height(b) : a < b;
    };
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < count; ++i) {
        if (open[i]) {
            order.push_back(i);
        }
    }
    std::sort(order.begin(), order.end(), higher);
    std::vector<std::size_t> parent(count), top(count);
    std::vector<u8> added(count);
    const auto find = [&](std::size_t i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    };
    std::vector<Saddle> saddles;
    for (const auto i : order) {
        parent[i] = i;
        top[i] = i;
        added[i] = 1;
        // At most four neighbours, so at most four distinct regions. Insert each
        // root at its place in height order; the count never passes the array.
        std::array<std::size_t, 4> roots{};
        std::size_t n = 0;
        Neighbors(i, grid.side, [&](std::size_t j) {
            if (!added[j] || j == i) {
                return;
            }
            const auto root = find(j);
            std::size_t k = 0;
            while (k < n && roots[k] != root) {
                ++k;
            }
            if (k < n || n == roots.size()) {
                return;
            }
            for (k = n++; k > 0 && higher(top[root], top[roots[k - 1]]); --k) {
                roots[k] = roots[k - 1];
            }
            roots[k] = root;
        });
        if (n == 0) {
            continue;
        }
        for (std::size_t k = 1; k < n; ++k) {
            const float rise = height(top[roots[k]]) - height(i);
            if (rise >= minimum) {
                saddles.push_back({i, top[roots[k]], rise});
            }
            parent[roots[k]] = roots[0];
        }
        parent[i] = roots[0];
    }
    return saddles;
}

Json SlopeHistogram(const std::vector<float>& slopes) {
    constexpr std::size_t kBins = 18;
    std::array<std::size_t, kBins> bins{};
    for (const float angle : slopes) {
        const auto bin = static_cast<std::size_t>(std::max(0.0f, angle) / 5.0f);
        ++bins[std::min(kBins - 1, bin)];
    }
    Json shares = Json::array();
    for (const auto n : bins) {
        shares.push_back(static_cast<double>(n) / static_cast<double>(slopes.size()));
    }
    return {{"bin_degrees", 5}, {"share", shares}};
}

// Shortest walkable path lengths from one cell out to `limit` metres, leaving them in
// `distance` (reset through `touched`). Eight-neighbour moves keep the length within a
// few percent of the true path.
void Walk(const Grid& grid,
          const std::vector<u8>& walkable,
          std::size_t from,
          float limit,
          std::vector<float>& distance,
          std::vector<std::size_t>& touched) {
    constexpr float kUnreached = std::numeric_limits<float>::max();
    using Entry = std::pair<float, std::size_t>;
    std::vector<Entry> heap;
    const auto push = [&](std::size_t i, float d) {
        if (d < distance[i] && d <= limit) {
            if (distance[i] == kUnreached) {
                touched.push_back(i);
            }
            distance[i] = d;
            heap.emplace_back(d, i);
            std::push_heap(heap.begin(), heap.end(), std::greater<>());
        }
    };
    push(from, 0.0f);
    const auto side = static_cast<std::ptrdiff_t>(grid.side);
    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), std::greater<>());
        const auto [d, i] = heap.back();
        heap.pop_back();
        if (d > distance[i]) {
            continue;
        }
        const auto x = static_cast<std::ptrdiff_t>(i % grid.side);
        const auto z = static_cast<std::ptrdiff_t>(i / grid.side);
        for (std::ptrdiff_t dz = -1; dz <= 1; ++dz) {
            for (std::ptrdiff_t dx = -1; dx <= 1; ++dx) {
                const auto nx = x + dx, nz = z + dz;
                if ((dx == 0 && dz == 0) || nx < 0 || nz < 0 || nx >= side || nz >= side) {
                    continue;
                }
                const auto j = static_cast<std::size_t>(nz * side + nx);
                if (walkable[j]) {
                    push(j, d + grid.step * (dx != 0 && dz != 0 ? 1.41421356f : 1.0f));
                }
            }
        }
    }
}

// Terrain height at a fractional cell position, bilinear between the four corners. A sight
// line that crosses a slope must not read the nearest cell: on a face that climbs 12 m a
// cell, half a cell of rounding lifts the ground 6 m into the line and a start on the
// slope would never see the summit above it.
float HeightAt(const Grid& grid, float x, float z) {
    const float limit = static_cast<float>(grid.side - 1);
    x = std::clamp(x, 0.0f, limit);
    z = std::clamp(z, 0.0f, limit);
    const auto x0 = std::min(static_cast<std::size_t>(x), grid.side - 2);
    const auto z0 = std::min(static_cast<std::size_t>(z), grid.side - 2);
    const float fx = x - static_cast<float>(x0), fz = z - static_cast<float>(z0);
    const auto at = [&](std::size_t dx, std::size_t dz) {
        return grid.cells[(z0 + dz) * grid.side + x0 + dx].height;
    };
    return glm::mix(glm::mix(at(0, 0), at(1, 0), fx), glm::mix(at(0, 1), at(1, 1), fx), fz);
}

// Nothing between eye and summit rises above the sight line.
bool InSight(const Grid& grid, std::size_t from, std::size_t to) {
    const auto side = grid.side;
    const float x0 = static_cast<float>(from % side), z0 = static_cast<float>(from / side);
    const float x1 = static_cast<float>(to % side), z1 = static_cast<float>(to / side);
    const float eye = grid.cells[from].height + kEyeHeight;
    const float target = grid.cells[to].height;
    const float cells = std::max(std::abs(x1 - x0), std::abs(z1 - z0));
    const int steps = static_cast<int>(cells * 2.0f);
    for (int k = 1; k < steps; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(steps);
        if (HeightAt(grid, x0 + (x1 - x0) * t, z0 + (z1 - z0) * t) >
            eye + (target - eye) * t + 0.5f) {
            return false;
        }
    }
    return true;
}

// The summit a start sees best: at least kLandmarkRelief above it, reached on foot at a
// path length within the window, in sight. `distance` holds Walk() results from `from`.
struct Landmark {
    bool found = false;
    std::size_t summit = 0;
    float path = 0;
    float relief = 0;
    // Why a start without one has none: how many summits of enough relief stand within
    // reach of the walk, how many of them the walk reaches, how many at a path length in
    // the window (the rest are too close or too far), and how many of those are in sight.
    std::size_t tall = 0, reached = 0, in_window = 0, in_sight = 0;
};

Landmark BestLandmark(const Grid& grid,
                      const std::vector<std::size_t>& summits,
                      const std::vector<float>& distance,
                      std::size_t from) {
    constexpr float kUnreached = std::numeric_limits<float>::max();
    const auto side = grid.side;
    Landmark best;
    best.path = kUnreached;
    for (const auto summit : summits) {
        const float relief = grid.cells[summit].height - grid.cells[from].height;
        if (relief < kLandmarkRelief) {
            continue;
        }
        // A path is never shorter than the straight line, less the foot search.
        const auto along = glm::distance(Vec2(grid.point(from).x, grid.point(from).z),
                                         Vec2(grid.point(summit).x, grid.point(summit).z));
        if (along > kLandmarkFar + 5.0f * grid.step) {
            continue;
        }
        // A summit can be too steep to stand on: reach its foot, within three cells.
        const auto sx = summit % side, sz = summit / side;
        float reach = kUnreached;
        for (auto nz = sz > 3 ? sz - 3 : 0; nz <= std::min(side - 1, sz + 3); ++nz) {
            for (auto nx = sx > 3 ? sx - 3 : 0; nx <= std::min(side - 1, sx + 3); ++nx) {
                reach = std::min(reach, distance[nz * side + nx]);
            }
        }
        ++best.tall;
        best.reached += reach <= kLandmarkFar;
        if (reach < kLandmarkNear || reach > kLandmarkFar) {
            continue;
        }
        ++best.in_window;
        if (!InSight(grid, from, summit)) {
            continue;
        }
        ++best.in_sight;
        if (reach < best.path) {
            best.found = true;
            best.summit = summit;
            best.path = reach;
            best.relief = relief;
        }
    }
    return best;
}
} // namespace

Json Passes(const Grid& grid, const std::vector<u8>& walkable) {
    const auto count = grid.cells.size();
    std::vector<u8> dry(count);
    for (std::size_t i = 0; i < count; ++i) {
        dry[i] = grid.cells[i].dry();
    }
    const auto all = Saddles(grid, dry, kPassProminence);
    const auto foot = Saddles(grid, walkable, kPassProminence);

    // Ranges as in Ranges(): dry land above the contour, long and high enough.
    std::vector<int> range_of(count, -1);
    std::vector<Json> ranges;
    Components(grid, kRangeContour, [&](const auto& component) {
        auto low = grid.point(component.front());
        auto high = low;
        for (const auto index : component) {
            const auto p = grid.point(index);
            low = glm::min(low, p);
            high = glm::max(high, p);
        }
        const float span = std::max(high.x - low.x, high.z - low.z);
        if (span >= kRangeSpan && high.y >= kRangeSummit) {
            for (const auto index : component) {
                range_of[index] = static_cast<int>(ranges.size());
            }
            ranges.push_back(
                {{"span_m", span}, {"summit_m", high.y}, {"saddles", 0}, {"walkable_passes", 0}});
        }
    });
    // A saddle below the range contour joins two separate ranges, so it belongs to neither:
    // the per-range tallies count passes through a range, the totals count every saddle.
    const auto tally = [&](const std::vector<Saddle>& list, const char* key) {
        for (const auto& saddle : list) {
            const int r = range_of[saddle.cell];
            if (r >= 0) {
                auto& value = ranges[static_cast<std::size_t>(r)][key];
                value = value.get<int>() + 1;
            }
        }
    };
    tally(all, "saddles");
    tally(foot, "walkable_passes");

    std::size_t long_lines = 0, long_lines_with_two = 0;
    for (const auto& range : ranges) {
        if (range["span_m"].get<float>() >= kPassRangeSpan) {
            ++long_lines;
            long_lines_with_two += range["walkable_passes"].get<int>() >= 2;
        }
    }
    Json listed = Json::array();
    for (const auto& pass : foot) {
        if (listed.size() < 24) {
            listed.push_back({{"position_m", Position(grid.point(pass.cell))},
                              {"prominence_m", pass.prominence}});
        }
    }
    return {{"prominence_m", kPassProminence},
            {"saddles", all.size()},
            {"walkable_passes", foot.size()},
            {"ranges", ranges},
            {"ridge_lines_over_1500m", long_lines},
            {"ridge_lines_over_1500m_with_two_walkable_passes", long_lines_with_two},
            {"walkable_passes_listed", listed}};
}

Json Landmarks(const Grid& grid, const Survey& survey) {
    constexpr float kUnreached = std::numeric_limits<float>::max();
    const auto summits = Summits(grid, std::numeric_limits<std::size_t>::max());
    const auto side = grid.side;
    const auto lattice =
        std::max<std::size_t>(1, static_cast<std::size_t>(kLandmarkLattice / grid.step));
    const auto margin = static_cast<std::size_t>(std::ceil(kLandmarkFar / grid.step)) + 1;
    std::vector<float> distance(grid.cells.size(), kUnreached);
    std::vector<std::size_t> touched;
    std::size_t starts = 0, served = 0, in_band = 0;
    std::vector<float> nearest;
    Json worst = nullptr;
    struct Example {
        std::size_t from, summit;
        float path;
    };
    std::vector<Example> served_examples;
    for (std::size_t z = margin; z + margin < side; z += lattice) {
        for (std::size_t x = margin; x + margin < side; x += lattice) {
            const auto from = z * side + x;
            if (!survey.walkable[from]) {
                continue;
            }
            ++starts;
            touched.clear();
            Walk(grid, survey.walkable, from, kLandmarkFar, distance, touched);
            const auto best = BestLandmark(grid, summits, distance, from);
            for (const auto i : touched) {
                distance[i] = kUnreached;
            }
            if (best.found) {
                ++served;
                nearest.push_back(best.path);
                in_band += best.relief <= 300.0f;
                served_examples.push_back({from, best.summit, best.path});
            } else if (worst.is_null()) {
                worst = Position(grid.point(from));
            }
        }
    }
    // Four starts spread over the walk lengths (shortest, two between, longest), not the
    // first four of the scan, which all sit in one corner of the map.
    std::stable_sort(served_examples.begin(),
                     served_examples.end(),
                     [](const Example& a, const Example& b) { return a.path < b.path; });
    Json examples = Json::array();
    const std::size_t picks = std::min<std::size_t>(4, served_examples.size());
    for (std::size_t k = 0; k < picks; ++k) {
        const auto& pick =
            served_examples[k * (served_examples.size() - 1) / std::max<std::size_t>(picks - 1, 1)];
        examples.push_back({{"start_m", Position(grid.point(pick.from))},
                            {"summit_m", Position(grid.point(pick.summit))},
                            {"path_m", pick.path}});
    }
    const auto share = [&](std::size_t n, std::size_t of) {
        return of ? static_cast<double>(n) / static_cast<double>(of) : 0.0;
    };
    Json report = {{"relief_min_m", kLandmarkRelief},
                   {"path_window_m", {kLandmarkNear, kLandmarkFar}},
                   {"starts", starts},
                   {"with_landmark", served},
                   {"share", share(served, starts)},
                   {"relief_within_300m_share", share(in_band, served)},
                   {"first_start_without_landmark_m", worst},
                   {"examples", examples}};
    if (!nearest.empty()) {
        report["path_m"] = Distribution(std::move(nearest));
    }
    return report;
}

constexpr float kSpawnReach = 1000.0f;
constexpr std::size_t kSpawnFootSearch = 3;

// Breadth-first over walkable cells from `from`. Fills `steps` (-1 outside the component)
// and returns the cells in visiting order.
std::vector<std::size_t> WalkComponent(const Grid& grid,
                                       const std::vector<u8>& walkable,
                                       std::size_t from,
                                       std::vector<int>& steps) {
    std::vector<std::size_t> queue{from};
    steps[from] = 0;
    for (std::size_t j = 0; j < queue.size(); ++j) {
        Neighbors(queue[j], grid.side, [&](std::size_t next) {
            if (walkable[next] && steps[next] < 0) {
                steps[next] = steps[queue[j]] + 1;
                queue.push_back(next);
            }
        });
    }
    return queue;
}

// How the walkable ground divides: a start that sits in a small pocket can never reach
// a landmark, a pass, or the far side.
Json WalkableComponents(const Grid& grid, const std::vector<u8>& walkable) {
    std::vector<int> steps(grid.cells.size(), -1);
    std::size_t count = 0, largest = 0, total = 0;
    for (std::size_t i = 0; i < walkable.size(); ++i) {
        total += walkable[i];
        if (walkable[i] && steps[i] < 0) {
            ++count;
            largest = std::max(largest, WalkComponent(grid, walkable, i, steps).size());
        }
    }
    return {{"count", count},
            {"largest_cells", largest},
            {"largest_share_of_walkable",
             total ? static_cast<double>(largest) / static_cast<double>(total) : 0.0}};
}

Grid Sample(const Generator& generator, JobSystem& jobs, int size_m, int step_m) {
    if (size_m < 1 || size_m > kMaxSizeM || step_m < 1 || step_m > size_m) {
        throw std::invalid_argument("require 1 <= step-m <= size-m <= 64000");
    }
    // Always cover both edges. Bound work by sample count, never by wall time.
    const int intervals = std::min(kMaxIntervals, size_m / step_m);
    const auto side = static_cast<std::size_t>(intervals) + 1;
    Grid grid{side,
              static_cast<float>(size_m) / static_cast<float>(intervals),
              std::vector<Cell>(side * side)};
    Parallel(jobs, [&](std::size_t lane) {
        const auto scope = generator.acquire_worldgen_sample_scope();
        // A default tile fits a hydro region. Finish the scalar generated-water
        // queries on the same worker while that tile's lake/hydro data is warm.
        constexpr std::size_t tile = 32;
        const auto tiles = (side + tile - 1) / tile;
        std::array<float, tile * tile> xs{}, zs{}, heights{};
        std::array<std::size_t, tile * tile> indices{};
        for (auto block = lane; block < tiles * tiles; block += kWorkers) {
            const auto x0 = block % tiles * tile;
            const auto z0 = block / tiles * tile;
            std::size_t count = 0;
            for (auto z = z0; z < std::min(side, z0 + tile); ++z) {
                for (auto x = x0; x < std::min(side, x0 + tile); ++x) {
                    indices[count] = z * side + x;
                    xs[count] = grid.coordinate(x);
                    zs[count] = grid.coordinate(z);
                    ++count;
                }
            }
            generator.ComputeShapedHeightsAtPositions(
                xs.data(), zs.data(), count, heights.data(), true);
            for (std::size_t j = 0; j < count; ++j) {
                const auto water = generator.GeneratedWaterAt(xs[j], zs[j]);
                grid.cells[indices[j]] = {heights[j], water.level, water.source};
            }
        }
    });
    return grid;
}

Survey Measure(const Grid& grid, JobSystem& jobs) {
    const auto side = grid.side;
    const auto count = grid.cells.size();
    if (side < 2 || side > kMaxIntervals + 1u || side * side != count ||
        !std::isfinite(grid.step) || grid.step < 1 ||
        std::round(grid.step * static_cast<float>(side - 1)) > kMaxSizeM) {
        throw std::invalid_argument("invalid mountain grid");
    }
    std::vector<float> heights, slopes;
    heights.reserve(count);
    slopes.reserve(count);
    for (const auto& cell : grid.cells) {
        if (!std::isfinite(cell.height) || !std::isfinite(cell.water)) {
            throw std::domain_error("non-finite sample");
        }
        heights.push_back(cell.height);
    }

    std::size_t land = 0, sea = 0, lake = 0, river = 0;
    std::size_t gentle = 0, moderate = 0, passable = 0, dry_passable = 0;
    std::vector<u8> walkable(count);
    const auto mm = [](float v) {
        return std::llround(static_cast<double>(v) * 1000.0);
    };
    for (std::size_t i = 0; i < count; ++i) {
        const auto& cell = grid.cells[i];
        if (cell.dry()) {
            ++land;
        } else if (cell.source == Generator::WaterSource::Lake) {
            ++lake;
        } else if (cell.source == Generator::WaterSource::River) {
            ++river;
        } else {
            ++sea;
        }

        // Like TerrainSlopeDegrees, use the steepest adjacent face on each
        // axis so a narrow crest cannot cancel out under central differences.
        float dx = 0, dz = 0;
        Neighbors(i, side, [&](std::size_t j) {
            auto& rise = i / side == j / side ? dx : dz;
            rise = std::max(rise, std::abs(heights[j] - heights[i]));
        });
        const auto normal = ::luminumbra::body::NormalQ15({mm(dx), mm(grid.step), mm(dz)});
        const bool allowed = ::luminumbra::body::WalkableTerrain(normal);
        const float angle = glm::degrees(std::atan2(std::hypot(dx, dz), grid.step));
        slopes.push_back(angle);
        gentle += allowed && angle <= 15.0f;
        moderate += allowed && angle > 15.0f && angle <= 30.0f;
        passable += allowed;
        walkable[i] = static_cast<u8>(allowed && cell.dry());
        dry_passable += walkable[i];
    }

    Survey survey;
    survey.walkable = walkable;
    survey.peaks = Summits(grid, 3);
    auto peaks = Json::array();
    for (const auto i : survey.peaks) {
        peaks.push_back(
            {{"position_m", Position(grid.point(i))}, {"camera_m", Position(Camera(grid, i))}});
    }
    const auto share = [count](std::size_t n) {
        return static_cast<double>(n) / static_cast<double>(count);
    };
    auto histogram = SlopeHistogram(slopes);
    survey.report = {{"samples", count},
                     {"side", side},
                     {"step_m", grid.step},
                     {"height_m", Distribution(std::move(heights))},
                     {"relief_m", Relief(grid)},
                     {"slope_degrees", Distribution(std::move(slopes))},
                     {"terrain_limit_degrees", kPlayerMaxSlopeDegrees},
                     {"slope_share",
                      {{"up_to_15", share(gentle)},
                       {"over_15_to_30", share(moderate)},
                       {"over_30_to_limit", share(passable - gentle - moderate)},
                       {"above_limit", share(count - passable)},
                       {"within_limit", share(passable)}}},
                     {"cover_share",
                      {{"land", share(land)},
                       {"sea", share(sea)},
                       {"lake", share(lake)},
                       {"river", share(river)}}},
                     {"walkable_land_share_of_map", share(dry_passable)},
                     {"walkable_share_of_land",
                      land ? static_cast<double>(dry_passable) / static_cast<double>(land) : 0.0},
                     {"walkable_components", WalkableComponents(grid, walkable)},
                     {"ranges", Ranges(grid)},
                     {"crossing", Connections(grid, walkable, jobs)},
                     {"peaks", std::move(peaks)},
                     {"profile_z_m", grid.point(survey.peaks.front()).z}};
    survey.report["slope_histogram"] = std::move(histogram);
    survey.report["passes"] = Passes(grid, survey.walkable);
    survey.report["landmarks"] = Landmarks(grid, survey);
    return survey;
}

Json Spawn(const Vec3& spawn, const Grid& grid, const Survey& survey) {
    const auto cell = [&](float coordinate) {
        return std::lround((coordinate - grid.coordinate(0)) / grid.step);
    };
    const auto column = cell(spawn.x), row = cell(spawn.z);
    const auto side = static_cast<long>(grid.side);
    Json report = {{"position_m", Position(spawn)}};
    if (column < 0 || row < 0 || column >= side || row >= side) {
        // Not measured: the map does not hold the spawn. A gate must treat this as a
        // failure of the survey, never as a pass.
        report["in_map"] = false;
        report["measured"] = false;
        report["trapped"] = nullptr;
        return report;
    }
    report["in_map"] = true;
    report["measured"] = true;
    // The spawn rule checks a metre-scale patch; the map sees only grid cells. Take the
    // nearest walkable cell within a few cells of the spawn as its ground.
    std::size_t start = grid.cells.size();
    long best = std::numeric_limits<long>::max();
    const auto reach = static_cast<long>(kSpawnFootSearch);
    for (long z = std::max(0L, row - reach); z <= std::min(side - 1, row + reach); ++z) {
        for (long x = std::max(0L, column - reach); x <= std::min(side - 1, column + reach); ++x) {
            const auto i = static_cast<std::size_t>(z * side + x);
            const long distance = (x - column) * (x - column) + (z - row) * (z - row);
            if (survey.walkable[i] && distance < best) {
                best = distance;
                start = i;
            }
        }
    }
    // A bound the map can meet: a kilometre of ground, or half the map when it is smaller.
    const float required =
        std::min(kSpawnReach, 0.5f * grid.step * static_cast<float>(grid.side - 1));
    report["required_reach_m"] = required;
    if (start == grid.cells.size()) {
        report["walkable_ground_near_spawn"] = false;
        report["reach_m"] = 0;
        report["path_reach_m"] = 0;
        report["component_cells"] = 0;
        report["trapped"] = true;
        return report;
    }
    report["walkable_ground_near_spawn"] = true;
    std::vector<int> steps(grid.cells.size(), -1);
    const auto component = WalkComponent(grid, survey.walkable, start, steps);
    // How far the component carries the player from the start, in a straight line. A
    // longest path would count a winding pocket as a kilometre.
    const auto origin = grid.point(start);
    float farthest = 0;
    for (const auto i : component) {
        const auto p = grid.point(i);
        farthest = std::max(farthest, std::hypot(p.x - origin.x, p.z - origin.z));
    }
    std::size_t walkable_total = 0;
    for (const auto w : survey.walkable) {
        walkable_total += w;
    }
    report["component_cells"] = component.size();
    report["component_share_of_walkable"] =
        static_cast<double>(component.size()) / static_cast<double>(walkable_total);
    report["reach_m"] = farthest;
    report["path_reach_m"] = static_cast<float>(steps[component.back()]) * grid.step;
    report["trapped"] = farthest < required;

    // The landmark the player sees from where they begin, by the rule of Landmarks(). The
    // report lists the tall summits that were in range when none qualifies, so a miss shows
    // whether the summit was too far, hidden, or off the walkable ground.
    constexpr float kUnreached = std::numeric_limits<float>::max();
    std::vector<float> distance(grid.cells.size(), kUnreached);
    std::vector<std::size_t> touched;
    Walk(grid, survey.walkable, start, kLandmarkFar, distance, touched);
    const auto summits = Summits(grid, std::numeric_limits<std::size_t>::max());
    const auto found = BestLandmark(grid, summits, distance, start);
    Json landmark = {{"found", found.found},
                     {"start_m", Position(origin)},
                     {"tall_summits_in_range", found.tall},
                     {"reached_on_foot", found.reached},
                     {"on_foot_400_to_900m", found.in_window},
                     {"in_sight", found.in_sight}};
    if (found.found) {
        landmark["summit_m"] = Position(grid.point(found.summit));
        landmark["path_m"] = found.path;
        landmark["relief_m"] = found.relief;
    } else {
        float nearest = kUnreached;
        for (const auto summit : summits) {
            if (grid.cells[summit].height - origin.y >= kLandmarkRelief) {
                const auto p = grid.point(summit);
                nearest = std::min(nearest, std::hypot(p.x - origin.x, p.z - origin.z));
            }
        }
        landmark["nearest_tall_summit_straight_m"] =
            nearest == kUnreached ? Json(nullptr) : Json(nearest);
    }
    report["landmark"] = std::move(landmark);
    return report;
}

Verdict Judge(const Json& report) {
    const auto& passes = report.at("passes");
    const auto& spawn = report.at("spawn");
    Verdict verdict;
    verdict.landmark_share = report.at("landmarks").at("share").get<double>();
    verdict.walkable_share = report.at("walkable_share_of_land").get<double>();
    verdict.ridge_lines = passes.at("ridge_lines_over_1500m").get<std::size_t>();
    verdict.every_ridge_line_passable =
        verdict.ridge_lines == passes.at("ridge_lines_over_1500m_with_two_walkable_passes");
    verdict.spawn_measured = spawn.at("measured").get<bool>();
    const auto& trapped = spawn.at("trapped");
    verdict.spawn_trapped = trapped.is_boolean() && trapped.get<bool>();
    verdict.start_has_landmark = verdict.spawn_measured && spawn.contains("landmark") &&
                                 spawn.at("landmark").at("found").get<bool>();
    return verdict;
}

std::vector<std::string> Failures(const Verdict& verdict, const Requirements& required) {
    std::vector<std::string> failed;
    if (verdict.landmark_share < required.landmark_share) {
        failed.push_back("landmark share " + std::to_string(verdict.landmark_share) + " below " +
                         std::to_string(required.landmark_share));
    }
    if (verdict.walkable_share < required.walkable_share) {
        failed.push_back("walkable share of land " + std::to_string(verdict.walkable_share) +
                         " below " + std::to_string(required.walkable_share));
    }
    if (required.passes && verdict.ridge_lines == 0) {
        failed.push_back("no ridge line over 1500 m on the map, so passes were not measured; "
                         "enlarge --size-m");
    } else if (required.passes && !verdict.every_ridge_line_passable) {
        failed.push_back("a ridge line over 1500 m has fewer than two walkable passes");
    }
    const bool needs_spawn = required.spawn || required.start_landmark;
    if (needs_spawn && !verdict.spawn_measured) {
        failed.push_back("spawn outside the survey map, so the start was not measured; "
                         "enlarge --size-m");
    } else if (required.spawn && verdict.spawn_trapped) {
        failed.push_back("the player start cannot reach a kilometre of walkable ground");
    } else if (required.start_landmark && !verdict.start_has_landmark) {
        failed.push_back("the player start has no landmark in sight at 400 to 900 m on foot");
    }
    return failed;
}

namespace {
constexpr int kStride = 2 * kMaxSurfaceRadius + 1;
constexpr int kExtent = 2 * RENDER_DISTANCE + 1;

// Revision one has a different activation surface from its visible terrain.
// Tile the real initial lists to cover the disc without reconstructing that surface.
std::vector<int> LegacyStacks(const Generator& generator, const Vec3& point) {
    constexpr int tiles = (RENDER_DISTANCE + kMaxSurfaceRadius) / kStride;
    const auto anchor = Generator::world_to_chunk_coords(point);
    std::vector<int> stacks(kExtent * kExtent);
    for (int tz = -tiles; tz <= tiles; ++tz) {
        for (int tx = -tiles; tx <= tiles; ++tx) {
            const Vec3 centre(static_cast<float>((anchor.x + tx * kStride) * CHUNK_SIZE_X),
                              point.y,
                              static_cast<float>((anchor.z + tz * kStride) * CHUNK_SIZE_Z));
            const auto chunks = generator.GetInitialChunkLoadList(centre);
            for (const auto& chunk : chunks) {
                const int x = chunk.x - anchor.x + RENDER_DISTANCE;
                const int z = chunk.z - anchor.z + RENDER_DISTANCE;
                if (x >= 0 && z >= 0 && x < kExtent && z < kExtent) {
                    ++stacks[static_cast<std::size_t>(z * kExtent + x)];
                }
            }
        }
    }
    return stacks;
}

// Heights at the points `at(i)` names: exact grid hits are reused and every missing
// height is batched, even off the map. Never interpolate a missing sample across a
// chunk-Y boundary.
template<typename At>
std::vector<float> HeightsAt(const Generator& generator,
                             const Grid& grid,
                             std::size_t count,
                             const At& at,
                             std::size_t& extra_samples) {
    std::vector<float> heights(count);
    std::vector<float> xs, zs;
    std::vector<std::size_t> missing;
    const auto lookup = [&](float coordinate) {
        return static_cast<std::size_t>(
            std::max(0L, std::lround((coordinate - grid.coordinate(0)) / grid.step)));
    };
    for (std::size_t i = 0; i < count; ++i) {
        const auto [x, z] = at(i);
        const auto col = lookup(x);
        const auto row = lookup(z);
        if (col < grid.side && row < grid.side && grid.coordinate(col) == x &&
            grid.coordinate(row) == z) {
            heights[i] = grid.cells[row * grid.side + col].height;
        } else {
            missing.push_back(i);
            xs.push_back(x);
            zs.push_back(z);
        }
    }
    extra_samples = missing.size();
    if (!missing.empty()) {
        std::vector<float> values(missing.size());
        generator.ComputeShapedHeightsAtPositions(
            xs.data(), zs.data(), values.size(), values.data(), true);
        for (std::size_t j = 0; j < missing.size(); ++j) {
            if (!std::isfinite(values[j])) {
                throw std::domain_error("non-finite column height");
            }
            heights[missing[j]] = values[j];
        }
    }
    return heights;
}

int ColumnStack(float lowest, float highest, const Vec3& point) {
    const int low = Generator::world_to_chunk_coords({point.x, lowest, point.z}).y;
    const int high = Generator::world_to_chunk_coords({point.x, highest, point.z}).y;
    std::size_t total = 0;
    if (!AddSurfaceColumnChunks(low, high, total)) {
        throw std::runtime_error("single column exceeds surface budget");
    }
    return static_cast<int>(total);
}

// compute_column_surface_span samples the four shared corners AND the centre. With
// crease relief on it reads a 5 x 5 lattice per column (four metre pitch, shared edges),
// which contains those five points.
std::vector<int> SurfaceStacks(const Generator& generator,
                               const Grid& grid,
                               const Vec3& point,
                               std::size_t& extra_samples) {
    const auto& params = generator.get_params();
    if (params.surface_sampling_revision < Systems::kSurfaceSamplingRevision) {
        return LegacyStacks(generator, point);
    }
    const auto anchor = Generator::world_to_chunk_coords(point);
    constexpr std::size_t centres = kExtent * kExtent;
    std::vector<int> stacks(centres);
    if (Systems::CreaseReliefActive(params)) {
        constexpr std::size_t cells = Systems::kCreaseSpanLattice - 1; // intervals per column
        constexpr std::size_t side = kExtent * cells + 1;
        constexpr float pitch = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(cells);
        const auto heights = HeightsAt(
            generator,
            grid,
            side * side,
            [&](std::size_t i) {
                const float x = static_cast<float>((anchor.x - RENDER_DISTANCE) * CHUNK_SIZE_X) +
                                pitch * static_cast<float>(i % side);
                const float z = static_cast<float>((anchor.z - RENDER_DISTANCE) * CHUNK_SIZE_Z) +
                                pitch * static_cast<float>(i / side);
                return std::pair{x, z};
            },
            extra_samples);
        for (std::size_t i = 0; i < centres; ++i) {
            const auto first = (i / kExtent) * cells * side + (i % kExtent) * cells;
            float lowest = heights[first], highest = lowest;
            for (std::size_t j = 0; j <= cells; ++j) {
                for (std::size_t k = 0; k <= cells; ++k) {
                    lowest = std::min(lowest, heights[first + j * side + k]);
                    highest = std::max(highest, heights[first + j * side + k]);
                }
            }
            stacks[i] = ColumnStack(lowest, highest, point);
        }
        return stacks;
    }

    constexpr std::size_t corners = kExtent + 1;
    const auto heights = HeightsAt(
        generator,
        grid,
        corners * corners + centres,
        [&](std::size_t i) {
            const bool centre = i < centres;
            const auto index = centre ? i : i - centres;
            const auto side = centre ? static_cast<std::size_t>(kExtent) : corners;
            const auto axis = [centre](int origin, std::size_t offset, int pitch) {
                const int column = origin - RENDER_DISTANCE + static_cast<int>(offset);
                return static_cast<float>(column * pitch + (centre ? pitch / 2 : 0));
            };
            return std::pair{axis(anchor.x, index % side, CHUNK_SIZE_X),
                             axis(anchor.z, index / side, CHUNK_SIZE_Z)};
        },
        extra_samples);
    for (std::size_t i = 0; i < centres; ++i) {
        const auto a = centres + (i / kExtent) * corners + i % kExtent;
        const auto b = a + corners;
        const auto bounds =
            std::minmax({heights[i], heights[a], heights[a + 1], heights[b], heights[b + 1]});
        stacks[i] = ColumnStack(bounds.first, bounds.second, point);
    }
    return stacks;
}

Json Demand(const Generator& generator, const Grid& grid, const Vec3& point) {
    std::size_t extra_samples = 0;
    const auto stacks = SurfaceStacks(generator, grid, point, extra_samples);
    const auto stack_at = [&](int dx, int dz) {
        const int index = (dz + RENDER_DISTANCE) * kExtent + dx + RENDER_DISTANCE;
        return stacks[static_cast<std::size_t>(index)];
    };
    int initial = 0;
    for (int dz = -kMaxSurfaceRadius; dz <= kMaxSurfaceRadius; ++dz) {
        for (int dx = -kMaxSurfaceRadius; dx <= kMaxSurfaceRadius; ++dx) {
            initial += stack_at(dx, dz);
        }
    }

    // Single surface anchor before pressure trimming. update_chunk_activation
    // keeps the two initial margins only through Chebyshev ring 12, while
    // *all* rings in the Euclidean disc keep the complete surface span.
    constexpr auto radii = std::to_array<int>({20, 24, RENDER_DISTANCE});
    auto discs = Json::array();
    for (const int r : radii) {
        int columns = 0, margins = 0, extra = 0;
        for (int dz = -r; dz <= r; ++dz) {
            for (int dx = -r; dx <= r; ++dx) {
                if (dx * dx + dz * dz > r * r) {
                    continue;
                }
                const int stack = stack_at(dx, dz);
                if (stack < 3) {
                    throw std::runtime_error("incomplete initial surface stack");
                }
                ++columns;
                extra += stack - 3;
                if (std::max(std::abs(dx), std::abs(dz)) <= kMaxSurfaceRadius) {
                    margins += 2;
                }
            }
        }
        const int wanted = columns + margins + extra;
        discs.push_back({{"radius_chunks", r},
                         {"columns", columns},
                         {"margin_chunks", margins},
                         {"extra_vertical_vs_flat", extra},
                         {"wanted", wanted},
                         {"headroom", static_cast<int>(kStreamingMaxActiveChunks) - wanted}});
    }
    return {{"position_m", Position(point)},
            {"supplementary_batch_samples", extra_samples},
            {"initial_chunks", initial},
            {"initial_headroom", static_cast<int>(kMaxSurfaceChunks) - initial},
            {"initial_extra_vs_flat", initial - 3 * kStride * kStride},
            {"discs", std::move(discs)}};
}
} // namespace

Json Activation(const Generator& generator,
                JobSystem& jobs,
                const Grid& grid,
                const Survey& survey) {
    std::vector<std::size_t> anchors{(grid.side / 2) * grid.side + grid.side / 2};
    anchors.insert(anchors.end(), survey.peaks.begin(), survey.peaks.end());
    std::vector<Json> rows(anchors.size());
    Parallel(jobs, [&](std::size_t lane) {
        const auto scope = generator.acquire_worldgen_sample_scope();
        for (auto j = lane; j < anchors.size(); j += kWorkers) {
            rows[j] = Demand(generator, grid, grid.point(anchors[j]));
        }
    });
    auto centre = std::move(rows.front());
    rows.erase(rows.begin());
    return {{"active_limit", kStreamingMaxActiveChunks},
            {"centre", std::move(centre)},
            {"peaks", std::move(rows)}};
}
} // namespace Luminumbra::World::Mountains
