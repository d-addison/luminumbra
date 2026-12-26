#include "MountainSurvey.h"

#include "body/BodyMotion.h"
#include "world/StreamingBounds.h"
#include "world/SurfaceWorkBudget.h"
#include "world/TerrainCollision.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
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
std::vector<std::size_t> Summits(const Grid& grid) {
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
    if (peaks.size() > 3) {
        peaks.resize(3);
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
} // namespace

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
    survey.peaks = Summits(grid);
    auto peaks = Json::array();
    for (const auto i : survey.peaks) {
        peaks.push_back(
            {{"position_m", Position(grid.point(i))}, {"camera_m", Position(Camera(grid, i))}});
    }
    const auto share = [count](std::size_t n) {
        return static_cast<double>(n) / static_cast<double>(count);
    };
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
                     {"ranges", Ranges(grid)},
                     {"crossing", Connections(grid, walkable, jobs)},
                     {"peaks", std::move(peaks)},
                     {"profile_z_m", grid.point(survey.peaks.front()).z}};
    return survey;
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

// compute_column_surface_span samples the four shared corners AND the centre.
// Reuse exact grid hits and batch all missing heights, even off the map. Never
// interpolate a missing sample across a chunk-Y boundary.
std::vector<int> SurfaceStacks(const Generator& generator,
                               const Grid& grid,
                               const Vec3& point,
                               std::size_t& extra_samples) {
    if (generator.get_params().surface_sampling_revision < Systems::kSurfaceSamplingRevision) {
        return LegacyStacks(generator, point);
    }
    const auto anchor = Generator::world_to_chunk_coords(point);
    constexpr std::size_t corners = kExtent + 1;
    constexpr std::size_t centres = kExtent * kExtent;
    std::vector<float> heights(corners * corners + centres);
    std::vector<float> xs, zs;
    std::vector<std::size_t> missing;
    xs.reserve(heights.size());
    zs.reserve(heights.size());
    missing.reserve(heights.size());
    const auto lookup = [&](float coordinate) {
        return static_cast<std::size_t>(
            std::max(0L, std::lround((coordinate - grid.coordinate(0)) / grid.step)));
    };
    for (std::size_t i = 0; i < heights.size(); ++i) {
        const bool centre = i < centres;
        const auto index = centre ? i : i - centres;
        const auto side = centre ? static_cast<std::size_t>(kExtent) : corners;
        const auto axis = [centre](int origin, std::size_t offset, int pitch) {
            const int column = origin - RENDER_DISTANCE + static_cast<int>(offset);
            return static_cast<float>(column * pitch + (centre ? pitch / 2 : 0));
        };
        const float x = axis(anchor.x, index % side, CHUNK_SIZE_X);
        const float z = axis(anchor.z, index / side, CHUNK_SIZE_Z);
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

    std::vector<int> stacks(centres);
    for (std::size_t i = 0; i < centres; ++i) {
        const auto a = centres + (i / kExtent) * corners + i % kExtent;
        const auto b = a + corners;
        const auto bounds =
            std::minmax({heights[i], heights[a], heights[a + 1], heights[b], heights[b + 1]});
        const int low = Generator::world_to_chunk_coords({point.x, bounds.first, point.z}).y;
        const int high = Generator::world_to_chunk_coords({point.x, bounds.second, point.z}).y;
        std::size_t total = 0;
        if (!AddSurfaceColumnChunks(low, high, total)) {
            throw std::runtime_error("single column exceeds surface budget");
        }
        stacks[i] = static_cast<int>(total);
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
