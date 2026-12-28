#include "LakeField.h"
#include "RegionCache.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace Luminumbra::World {
namespace {
constexpr int kReach = LakeField::kReachNodes + LakeField::kBankNodes;
constexpr int kSide = 2 * kReach + 1;
constexpr std::size_t kNodes = static_cast<std::size_t>(kSide) * kSide;
constexpr int kContours = 8;
// Fewer wet nodes than this (about 40 m across) is not worth a lake.
constexpr int kMinWetNodes = 12;

float NodeWorld(std::int64_t node) {
    return static_cast<float>(node * LakeField::kPitchM);
}

// One order for every pair of nodes, so equal samples still have one peak.
bool Higher(float a, std::int64_t ax, std::int64_t az, float b, std::int64_t bx, std::int64_t bz) {
    return std::tie(a, ax, az) > std::tie(b, bx, bz);
}

float CarveDepth(float bed, float level, float weight, const LakeField::Params& params) {
    return std::clamp(bed - (level - params.depth_m * weight), 0.0f, params.max_carve_m * weight);
}

// Lattice nodes around a peak.
struct Region {
    std::vector<std::uint8_t> inside = std::vector<std::uint8_t>(kNodes, 0);
    std::vector<int> nodes;
};

int Index(int x, int z) {
    return z * kSide + x;
}

// The nodes joined to the peak at or above the contour. Diagonal neighbours count, so no lattice
// square ever has a corner in two different lakes. Empty when the contour does not close within
// reach, or when a higher peak stands inside it: that lake belongs to the higher peak.
std::optional<Region> CloseContour(const std::vector<float>& noise,
                                   std::int64_t peak_x,
                                   std::int64_t peak_z,
                                   float contour) {
    const int centre = Index(kReach, kReach);
    const float peak = noise[static_cast<std::size_t>(centre)];
    Region region;
    region.inside[static_cast<std::size_t>(centre)] = 1;
    region.nodes.push_back(centre);
    for (std::size_t next = 0; next < region.nodes.size(); ++next) {
        const int x = region.nodes[next] % kSide, z = region.nodes[next] / kSide;
        if (x == 0 || z == 0 || x == kSide - 1 || z == kSide - 1)
            return std::nullopt;
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                const int at = Index(x + dx, z + dz);
                const auto node = static_cast<std::size_t>(at);
                if (region.inside[node] != 0 || noise[node] < contour)
                    continue;
                if (Higher(noise[node],
                           peak_x + x + dx - kReach,
                           peak_z + z + dz - kReach,
                           peak,
                           peak_x,
                           peak_z))
                    return std::nullopt;
                region.inside[node] = 1;
                region.nodes.push_back(at);
            }
        }
    }
    return region;
}

} // namespace

// The noise around the highest peak of one cell. It needs no ground.
struct LakeField::Shape {
    bool exists = false;
    std::int64_t peak_x = 0, peak_z = 0;
    float peak = 0.0f;
    std::vector<float> noise;    // centred on the peak, one node beyond the widest contour
    std::vector<float> contours; // the ones that close, widest first
    int extent = 0;              // reach of the widest one, in nodes
    int kept() const {
        return extent + 1;
    }
};

// Neighborhoods need candidates and shapes, candidates need only shapes. Each table can
// therefore wait for another worker building the same cell without a cycle.
struct LakeField::Caches {
    explicit Caches(std::size_t cells)
        : shapes(cells / 8)
        , candidates(cells / 4)
        , nearby(cells) {}

    RegionCache<Shape> shapes;
    RegionCache<std::shared_ptr<const Lake>> candidates;
    RegionCache<Lakes> nearby;
};

bool LakeField::Lake::holds(std::int64_t node_x, std::int64_t node_z) const {
    const auto x = node_x - min_x, z = node_z - min_z;
    if (x < 0 || z < 0 || x >= width || z >= height)
        return false;
    return field[static_cast<std::size_t>(z * width + x)] >= contour;
}

LakeField::LakeField(const Params& params,
                     NoiseSampler noise,
                     GroundSampler ground,
                     const LakeField* warm)
    : m_params(params)
    , m_noise(std::move(noise))
    , m_ground(std::move(ground))
    , m_caches(warm ? warm->m_caches
                    : std::make_shared<Caches>(std::min(params.cache_cells, kMaxCacheCells))) {}

LakeField::~LakeField() = default;

std::int64_t LakeField::CellOf(float world) {
    return static_cast<std::int64_t>(std::floor(world / static_cast<float>(kCellM)));
}

LakeField::Shape LakeField::build_shape(Key cell) const {
    Shape shape;
    // One node beyond the cell on each side: a peak has to beat all of its neighbours, so the
    // slope of a hill that peaks in the next cell never counts.
    constexpr int side = kCellNodes + 2;
    const std::int64_t origin_x = cell.first * kCellNodes - 1;
    const std::int64_t origin_z = cell.second * kCellNodes - 1;
    std::vector<float> xs(static_cast<std::size_t>(side) * side), zs(xs.size()), noise(xs.size());
    for (std::size_t i = 0; i < xs.size(); ++i) {
        xs[i] = NodeWorld(origin_x + static_cast<std::int64_t>(i % side));
        zs[i] = NodeWorld(origin_z + static_cast<std::int64_t>(i / side));
    }
    m_noise(xs, zs, noise);
    std::size_t samples = noise.size();
    for (int z = 1; z < side - 1; ++z) {
        for (int x = 1; x < side - 1; ++x) {
            const float value = noise[static_cast<std::size_t>(z * side + x)];
            const std::int64_t node_x = origin_x + x, node_z = origin_z + z;
            if (value <= m_params.threshold ||
                (shape.exists &&
                 !Higher(value, node_x, node_z, shape.peak, shape.peak_x, shape.peak_z)))
                continue;
            bool top = true;
            for (int i = 0; i < 9 && top; ++i) {
                const int dx = i % 3 - 1, dz = i / 3 - 1;
                top = i == 4 || Higher(value,
                                       node_x,
                                       node_z,
                                       noise[static_cast<std::size_t>((z + dz) * side + x + dx)],
                                       node_x + dx,
                                       node_z + dz);
            }
            if (top) {
                shape.exists = true;
                shape.peak = value;
                shape.peak_x = node_x;
                shape.peak_z = node_z;
            }
        }
    }
    if (shape.exists) {
        xs.resize(kNodes);
        zs.resize(kNodes);
        shape.noise.resize(kNodes);
        for (std::size_t i = 0; i < kNodes; ++i) {
            xs[i] = NodeWorld(shape.peak_x - kReach + static_cast<std::int64_t>(i % kSide));
            zs[i] = NodeWorld(shape.peak_z - kReach + static_cast<std::int64_t>(i / kSide));
        }
        m_noise(xs, zs, shape.noise);
        samples += kNodes;
        // The two lattices may be evaluated in different batches; keep one value for the peak.
        shape.peak = shape.noise[static_cast<std::size_t>(Index(kReach, kReach))];
        // At its middle value the noise is connected across the world, so nothing closes below it.
        const float lowest = std::max(m_params.threshold, 0.0f);
        for (int i = 0; i < kContours && shape.peak > lowest; ++i) {
            const float contour =
                lowest + (shape.peak - lowest) * static_cast<float>(i) / kContours;
            const auto region = CloseContour(shape.noise, shape.peak_x, shape.peak_z, contour);
            if (!region)
                continue;
            if (shape.contours.empty()) {
                for (const int node : region->nodes)
                    shape.extent = std::max({shape.extent,
                                             std::abs(node % kSide - kReach),
                                             std::abs(node / kSide - kReach)});
            }
            shape.contours.push_back(contour);
        }
        shape.exists = !shape.contours.empty();
        // Only the widest contour and its neighbours are ever read again.
        std::vector<float> kept;
        if (shape.exists) {
            const int reach = shape.kept();
            kept.reserve(static_cast<std::size_t>(2 * reach + 1) * (2 * reach + 1));
            for (int z = kReach - reach; z <= kReach + reach; ++z) {
                const auto row = shape.noise.begin() + Index(kReach - reach, z);
                kept.insert(kept.end(), row, row + 2 * reach + 1);
            }
        }
        shape.noise = std::move(kept);
    }
    const std::lock_guard lock(m_work_mutex);
    m_work.noise_samples += samples;
    return shape;
}

std::shared_ptr<const LakeField::Lake> LakeField::build_candidate(const Shape& shape) const {
    if (!shape.exists)
        return nullptr;
    // The contours never look beyond the kept part.
    std::vector<float> noise(kNodes, std::numeric_limits<float>::lowest());
    for (int z = -shape.kept(), at = 0; z <= shape.kept(); ++z) {
        const int width = 2 * shape.kept() + 1;
        std::copy_n(shape.noise.begin() + at,
                    width,
                    noise.begin() + Index(kReach - shape.kept(), kReach + z));
        at += width;
    }
    // Ground for the widest contour and its bank serves every narrower one.
    const auto widest = CloseContour(noise, shape.peak_x, shape.peak_z, shape.contours.front());
    std::vector<int> slot(kNodes, -1), sampled;
    for (const int node : widest->nodes) {
        for (int i = 0; i < 9; ++i) {
            const int at = node + Index(i % 3 - 1, i / 3 - 1);
            if (slot[static_cast<std::size_t>(at)] < 0) {
                slot[static_cast<std::size_t>(at)] = static_cast<int>(sampled.size());
                sampled.push_back(at);
            }
        }
    }
    std::vector<float> xs(sampled.size()), zs(xs.size()), bed(xs.size()), hold(xs.size());
    for (std::size_t i = 0; i < sampled.size(); ++i) {
        xs[i] = NodeWorld(shape.peak_x - kReach + sampled[i] % kSide);
        zs[i] = NodeWorld(shape.peak_z - kReach + sampled[i] / kSide);
    }
    m_ground(xs, zs, bed, hold);
    {
        const std::lock_guard lock(m_work_mutex);
        m_work.ground_samples += xs.size();
    }

    std::optional<Region> best;
    float best_contour = 0.0f, best_level = 0.0f;
    int best_wet = kMinWetNodes - 1;
    for (const float contour : shape.contours) {
        auto region = CloseContour(noise, shape.peak_x, shape.peak_z, contour);
        // The shore runs through the lattice squares with corners on both sides, so the ground
        // has to stand above the water at all of their corners.
        float lowest = std::numeric_limits<float>::max();
        for (const int node : region->nodes) {
            for (int i = 0; i < 9; ++i) {
                const auto at = static_cast<std::size_t>(node + Index(i % 3 - 1, i / 3 - 1));
                if (region->inside[at] == 0)
                    lowest = std::min(
                        {lowest,
                         hold[static_cast<std::size_t>(slot[at])],
                         hold[static_cast<std::size_t>(slot[static_cast<std::size_t>(node)])]});
            }
        }
        // Beside the sea there is less height to spare, so the bank may shrink to the freeboard.
        const float shallowest = m_params.floor_level_m + kFreeboardM;
        const float level = std::max(lowest - std::max(kFreeboardM, m_params.bank_m),
                                     std::min(lowest - kFreeboardM, shallowest));
        if (level < shallowest)
            continue;
        int wet = 0;
        for (const int node : region->nodes) {
            const auto at = static_cast<std::size_t>(node);
            const float ground = bed[static_cast<std::size_t>(slot[at])];
            const float weight = (noise[at] - contour) / (shape.peak - contour);
            wet += ground - CarveDepth(ground, level, weight, m_params) < level ? 1 : 0;
        }
        if (wet > best_wet) {
            best_wet = wet;
            best_contour = contour;
            best_level = level;
            best = std::move(region);
        }
    }
    if (!best)
        return nullptr;

    int min_x = kSide, min_z = kSide, max_x = 0, max_z = 0;
    for (const int node : best->nodes) {
        min_x = std::min(min_x, node % kSide - kBankNodes);
        max_x = std::max(max_x, node % kSide + kBankNodes);
        min_z = std::min(min_z, node / kSide - kBankNodes);
        max_z = std::max(max_z, node / kSide + kBankNodes);
    }
    auto lake = std::make_shared<Lake>();
    lake->peak_x = shape.peak_x;
    lake->peak_z = shape.peak_z;
    lake->peak = shape.peak;
    lake->contour = best_contour;
    lake->level = best_level;
    lake->min_x = shape.peak_x - kReach + min_x;
    lake->min_z = shape.peak_z - kReach + min_z;
    lake->width = max_x - min_x + 1;
    lake->height = max_z - min_z + 1;
    lake->field.reserve(static_cast<std::size_t>(lake->width) *
                        static_cast<std::size_t>(lake->height));
    for (int z = min_z; z <= max_z; ++z) {
        for (int x = min_x; x <= max_x; ++x) {
            const auto at = static_cast<std::size_t>(Index(x, z));
            // Another hill of the noise can stand in this rectangle; it is not this lake.
            const bool other = best->inside[at] == 0 && noise[at] >= best_contour;
            lake->field.push_back(other ? best_contour - 1.0f : noise[at]);
        }
    }
    return lake;
}

std::shared_ptr<const LakeField::Shape> LakeField::shape(Key cell, bool wait) const {
    const auto build = [&] {
        return build_shape(cell);
    };
    return wait ? m_caches->shapes.get(cell, build) : m_caches->shapes.try_get(cell, build);
}

std::shared_ptr<const std::shared_ptr<const LakeField::Lake>>
LakeField::candidate(Key cell, bool wait) const {
    // The shape comes first: a build must not find it missing and wait for another thread.
    const auto mine = shape(cell, wait);
    if (!mine)
        return nullptr;
    const auto build = [&] {
        return build_candidate(*mine);
    };
    return wait ? m_caches->candidates.get(cell, build) : m_caches->candidates.try_get(cell, build);
}

bool LakeField::Touch(const Lake& a, const Lake& b) {
    constexpr int gap = 2 * kBankNodes;
    const auto first_x = std::max(a.min_x, b.min_x - gap);
    const auto first_z = std::max(a.min_z, b.min_z - gap);
    const auto last_x = std::min(a.min_x + a.width, b.min_x + b.width + gap);
    const auto last_z = std::min(a.min_z + a.height, b.min_z + b.height + gap);
    for (auto z = first_z; z < last_z; ++z) {
        for (auto x = first_x; x < last_x; ++x) {
            if (!a.holds(x, z))
                continue;
            for (int dz = -gap; dz <= gap; ++dz)
                for (int dx = -gap; dx <= gap; ++dx)
                    if (b.holds(x + dx, z + dz))
                        return true;
        }
    }
    return false;
}

// A lake gives way to every candidate with a higher peak that it touches, even one that gives way
// itself. That needs no order between the decisions, so it looks no further than the rivals.
LakeField::Decision LakeField::lake(Key cell, bool wait) const {
    const Decision busy{true, nullptr}, none;
    const auto mine = shape(cell, wait);
    if (!mine)
        return busy;
    if (!mine->exists)
        return none;
    const auto own = candidate(cell, wait);
    if (!own)
        return busy;
    if (!*own)
        return none;
    for (int dz = -kRivalCells; dz <= kRivalCells; ++dz) {
        for (int dx = -kRivalCells; dx <= kRivalCells; ++dx) {
            const Key at{cell.first + dx, cell.second + dz};
            const auto rival = at == cell ? mine : shape(at, wait);
            if (!rival)
                return busy;
            if (at == cell || !rival->exists ||
                !Higher(rival->peak,
                        rival->peak_x,
                        rival->peak_z,
                        mine->peak,
                        mine->peak_x,
                        mine->peak_z))
                continue;
            // The widest shapes stay apart in most pairs; only the others need ground.
            const auto reach = mine->extent + rival->extent + 2 * kBankNodes;
            if (std::llabs(rival->peak_x - mine->peak_x) > reach ||
                std::llabs(rival->peak_z - mine->peak_z) > reach)
                continue;
            const auto other = candidate(at, wait);
            if (!other)
                return busy;
            if (*other && Touch(**own, **other))
                return none;
        }
    }
    return {false, *own};
}

std::shared_ptr<const LakeField::Lakes> LakeField::LakesNear(std::int64_t cell_x,
                                                             std::int64_t cell_z) const {
    const Key cell{cell_x, cell_z};
    std::shared_ptr<const Lakes> known;
    if (m_caches->nearby.read(cell, [&](const auto& value) { known = value; }))
        return known;
    // Cells that another thread is busy with come last, so that threads which need the same lakes
    // share the work. A given up cell asked for nothing that it does not need.
    constexpr int kSpan = 2 * kColumnCells + 1;
    std::array<std::shared_ptr<const Lake>, kSpan * kSpan> found;
    std::array<int, kSpan * kSpan> open;
    std::iota(open.begin(), open.end(), 0);
    auto left = open.size();
    for (bool wait = false; left > 0;) {
        const auto before = left;
        left = 0;
        for (std::size_t i = 0; i < before; ++i) {
            const int at = open[i];
            auto decision =
                lake({cell_x + at % kSpan - kColumnCells, cell_z + at / kSpan - kColumnCells},
                     wait && i == 0);
            if (decision.busy)
                open[left++] = at;
            else
                found[static_cast<std::size_t>(at)] = std::move(decision.lake);
        }
        wait = left == before;
    }
    auto around = std::make_shared<Lakes>();
    const std::int64_t first_x = cell_x * kCellNodes, first_z = cell_z * kCellNodes;
    for (auto& lake : found) {
        if (lake && lake->min_x <= first_x + kCellNodes && lake->min_x + lake->width > first_x &&
            lake->min_z <= first_z + kCellNodes && lake->min_z + lake->height > first_z)
            around->push_back(std::move(lake));
    }
    return m_caches->nearby.insert(cell, around);
}

bool LakeField::known(std::int64_t cell_x, std::int64_t cell_z) const {
    return m_caches->nearby.contains({cell_x, cell_z});
}

std::optional<LakeField::Column> LakeField::At(const Lakes& lakes, float world_x, float world_z) {
    const float node_x = world_x / static_cast<float>(kPitchM);
    const float node_z = world_z / static_cast<float>(kPitchM);
    const float floor_x = std::floor(node_x), floor_z = std::floor(node_z);
    const float tx = node_x - floor_x, tz = node_z - floor_z;
    for (const auto& lake : lakes) {
        const auto x = static_cast<std::int64_t>(floor_x) - lake->min_x;
        const auto z = static_cast<std::int64_t>(floor_z) - lake->min_z;
        if (x < 0 || z < 0 || x + 1 >= lake->width || z + 1 >= lake->height)
            continue;
        const auto at = static_cast<std::size_t>(z * lake->width + x);
        const auto row = static_cast<std::size_t>(lake->width);
        const auto& field = lake->field;
        const float a = field[at] + (field[at + 1] - field[at]) * tx;
        const float b = field[at + row] + (field[at + row + 1] - field[at + row]) * tx;
        const float value = a + (b - a) * tz;
        if (value >= lake->contour)
            return Column{lake->level, (value - lake->contour) / (lake->peak - lake->contour)};
    }
    return std::nullopt;
}

float LakeField::Carve(const Column& column, float bed) const {
    return CarveDepth(bed, column.level, column.weight, m_params);
}

float LakeField::RiverSurface(const Column& column, float surface) const {
    constexpr float kMeetWeight = 0.25f; // where a river is down at the lake
    constexpr float kMouthWeight = 0.1f; // from here on it stands at most kMouthM above the lake
    constexpr float kMouthM = 0.9f;
    constexpr float kMouthFallM = 3.0f;
    const float over = std::max(0.0f, surface - column.level);
    const float ramp = surface - over * std::min(column.weight / kMeetWeight, 1.0f);
    const float mouth =
        column.level + kMouthM + kMouthFallM * std::max(0.0f, 1.0f - column.weight / kMouthWeight);
    return std::min(ramp, mouth);
}

LakeField::Work LakeField::work() const {
    const std::lock_guard lock(m_work_mutex);
    auto work = m_work;
    work.waits = m_caches->shapes.stats().waits + m_caches->candidates.stats().waits;
    return work;
}

LakeField::Memory LakeField::memory() const {
    Memory memory;
    m_caches->shapes.for_each([&](const Shape& shape) {
        ++memory.shapes;
        memory.bytes +=
            sizeof(Shape) + (shape.noise.capacity() + shape.contours.capacity()) * sizeof(float);
    });
    m_caches->candidates.for_each([&](const std::shared_ptr<const Lake>& lake) {
        ++memory.candidates;
        memory.bytes += sizeof(lake);
        if (lake)
            memory.bytes += sizeof(Lake) + lake->field.capacity() * sizeof(float);
    });
    m_caches->nearby.for_each([&](const Lakes& lakes) {
        ++memory.cells;
        memory.bytes += sizeof(lakes) + lakes.capacity() * sizeof(lakes.front());
    });
    return memory;
}

LakeField::CacheStats LakeField::cache_stats() const {
    const auto table = [](const auto& cache) {
        const auto stats = cache.stats();
        return TableStats{cache.capacity(), stats.entries, stats.built};
    };
    CacheStats result{
        table(m_caches->shapes), table(m_caches->candidates), table(m_caches->nearby)};
    m_caches->shapes.visit_entries([&](const auto& shape) {
        const auto floats = shape->noise.capacity() + shape->contours.capacity();
        result.shape_bytes += sizeof(Shape) + sizeof(float) * floats;
    });
    // One lake can be held by multiple lists even after its candidate slot was recycled.
    std::unordered_set<const Lake*> counted;
    const auto count_lake = [&](const auto& lake) {
        if (lake && counted.insert(lake.get()).second)
            result.lake_bytes += sizeof(Lake) + sizeof(float) * lake->field.capacity();
    };
    m_caches->candidates.visit_entries([&](const auto& candidate) { count_lake(*candidate); });
    m_caches->nearby.visit_entries([&](const auto& lakes) {
        result.neighborhood_bytes += sizeof(Lakes) + sizeof(Lakes::value_type) * lakes->capacity();
        for (const auto& lake : *lakes)
            count_lake(lake);
    });
    result.payload_bytes = result.shape_bytes + result.lake_bytes + result.neighborhood_bytes;
    return result;
}

} // namespace Luminumbra::World
