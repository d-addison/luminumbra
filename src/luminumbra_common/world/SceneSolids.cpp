#include "SceneSolids.h"

#include "../core/InstalledPacks.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "LandmarkVolumes.h"
#include "PlantSites.h"
#include "RockSites.h"
#include "SolidDigest.h"
#include "luminumbra/core/Types.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>

namespace Luminumbra::World {
namespace {
namespace body = ::luminumbra::body;
using Poses = std::vector<body::RockPose>;

constexpr int kCellColumns = static_cast<int>(kScatterCellSize) / CHUNK_SIZE_X;
static_assert(kCellColumns * CHUNK_SIZE_X == static_cast<int>(kScatterCellSize));
constexpr std::size_t kKeptColumns = 4096;
constexpr std::size_t kKeptCells = 64;
// Name the solids of each kind apart from the draws of their sites.
constexpr std::uint64_t kTreeSolid = 0x54524545ull;
constexpr std::uint64_t kBoulderSolid = 0x424F554Cull;

int CellOf(int column) {
    return column >= 0 ? column / kCellColumns : -((-column + kCellColumns - 1) / kCellColumns);
}

bool ValidPosition(const glm::vec3& at) {
    // ColumnOf converts to int and MakeLocal computes the column corner in integer metres.
    const auto in_range = [](double value) {
        return value >= std::numeric_limits<int>::min() && value <= std::numeric_limits<int>::max();
    };
    return in_range(at.x) && std::isfinite(at.y) && in_range(at.z);
}

std::pair<int, int> ColumnOf(const glm::vec3& at) {
    return {static_cast<int>(std::floor(at.x / static_cast<float>(CHUNK_SIZE_X))),
            static_cast<int>(std::floor(at.z / static_cast<float>(CHUNK_SIZE_Z)))};
}

// Tells the owners of solids apart too. It never reaches a digest or a save.
std::uint64_t NextRevision() noexcept {
    static std::atomic<std::uint64_t> revision{0};
    return detail::NextGrownRevision(revision);
}

auto PoseKey(const body::RockPose& pose) {
    const auto& p = pose.origin;
    return std::tie(pose.id, pose.shape, p.x, p.y, p.z, pose.yaw, pose.scale, pose.stretch);
}

void MakeLocal(body::RockPose& pose, const std::pair<int, int>& column) {
    pose.origin.x -= static_cast<float>(column.first * CHUNK_SIZE_X);
    pose.origin.z -= static_cast<float>(column.second * CHUNK_SIZE_Z);
}

float BoulderNoise(int a, int b) {
    // Unsigned throughout: the products overflow a signed int.
    const auto ua = static_cast<std::uint32_t>(a) * 73856093u;
    const auto ub = static_cast<std::uint32_t>(b) * 19349663u;
    return ScatterUnit(ScatterMix(static_cast<std::uint64_t>(ua ^ ub)));
}

body::RockShape Boulder(std::size_t kind) {
    const auto points = BoulderPoints(kind);
    body::RockSolid solid;
    solid.kind = body::RockSolid::Kind::Hull;
    solid.points.assign(points.begin(), points.end());
    const auto box = body::BoxOf(solid);
    body::RockShape shape;
    shape.part = "boulder";
    shape.solids.push_back(std::move(solid));
    shape.bottom = box.center.y - box.half_extents.y;
    shape.height = box.half_extents.y * 2;
    return shape;
}

// One metre of radius. A stretch sets the height, and one round end lies underground.
constexpr float kGrownHeight = 3.0f;
body::RockShape GrownShape() {
    body::RockSolid solid;
    solid.kind = body::RockSolid::Kind::Capsule;
    solid.center = {0, 1, 0};
    solid.radius = 1;
    solid.half_height = 1;
    return {"plant", {std::move(solid)}, -1, 4};
}

// The part of an even choice among `count`, as the client's scatter makes it.
std::size_t Pick(float roll, std::size_t count) {
    return std::min(static_cast<std::size_t>(roll * static_cast<float>(count)), count - 1);
}

struct Scenery {
    std::uint64_t seed = 0;
    std::vector<std::string> biomes;
    PlantSiteRules plants;
    RockSiteRules rocks;
    ScatterQueries queries;
};

void AddTrees(const Scenery& scenery,
              const std::vector<body::RockShape>& trunks,
              int cell_x,
              int cell_z,
              Poses& out) {
    for (const auto& tree : StandingTrees(
             scenery.seed, scenery.biomes, scenery.plants, scenery.queries, cell_x, cell_z)) {
        const auto kind = Pick(tree.part_roll, trunks.size());
        if (trunks[kind].solids.front().radius * tree.scale.x < kSolidTrunkRadius)
            continue;
        out.push_back({ScatterMix(tree.rank ^ kTreeSolid),
                       SceneSolids::TreeShape(kind),
                       tree.position,
                       tree.yaw,
                       tree.scale.x});
    }
}

void AddBoulders(const Scenery& scenery,
                 const RockShapes& kit,
                 std::size_t trees,
                 int cell_x,
                 int cell_z,
                 Poses& out) {
    static const auto tops = [] {
        std::array<float, kBoulderKinds> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            const auto shape = Boulder(i);
            result[i] = shape.bottom + shape.height;
        }
        return result;
    }();
    for (const auto& rock :
         RockSites(scenery.seed, scenery.biomes, scenery.rocks, scenery.queries, cell_x, cell_z)) {
        if (kit && ChooseRock(rock.surface, *kit))
            continue; // RockField has it
        const auto kind = Pick(rock.part_roll, kBoulderKinds);
        const auto& landmarks = scenery.plants.landmarks;
        if (landmarks && !landmarks->allows({rock.position.x, rock.position.z},
                                            std::max(0.0f, tops[kind] * rock.scale.y - rock.settle),
                                            rock.rank))
            continue;
        out.push_back({ScatterMix(rock.rank ^ kBoulderSolid),
                       SceneSolids::BoulderShape(trees, kind),
                       rock.position,
                       rock.yaw,
                       rock.scale.x,
                       rock.scale.y / rock.scale.x});
    }
}
} // namespace

bool GrownTrunk::valid() const {
    if (!ValidPosition(base) || !std::isfinite(radius) || radius <= 0 || !std::isfinite(height) ||
        height <= 0)
        return false;
    const float denominator = kGrownHeight * radius;
    if (!std::isfinite(denominator) || denominator <= 0)
        return false;
    const float stretch = height / denominator;
    return std::isfinite(stretch) && stretch > 0;
}

std::array<glm::vec3, kBoulderPoints> BoulderPoints(std::size_t kind) {
    constexpr float t = 1.6180339887f;
    constexpr std::array<glm::vec3, kBoulderPoints> kCorners{{{-1, t, 0},
                                                              {1, t, 0},
                                                              {-1, -t, 0},
                                                              {1, -t, 0},
                                                              {0, -1, t},
                                                              {0, 1, t},
                                                              {0, -1, -t},
                                                              {0, 1, -t},
                                                              {t, 0, -1},
                                                              {t, 0, 1},
                                                              {-t, 0, -1},
                                                              {-t, 0, 1}}};
    const int p = static_cast<int>(kind);
    const glm::vec3 size(0.7f + 0.7f * BoulderNoise(p, 1),
                         0.45f + 0.7f * BoulderNoise(p, 2),
                         0.7f + 0.7f * BoulderNoise(p, 3));
    std::array<glm::vec3, kBoulderPoints> points;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const float roughness = 0.72f + 0.55f * BoulderNoise(p * 13 + static_cast<int>(i), 7);
        points[i] = glm::normalize(kCorners[i]) * roughness * size;
    }
    return points;
}

SolidShapes InstalledSolidShapes(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> packs;
    for (const auto& pack : Content::InstalledKitPacks(root))
        packs.push_back(pack.directory);
    return {LoadRockShapes(packs), LoadTrunkShapes(packs)};
}

std::uint64_t SolidKitDigest(std::uint64_t rocks, std::uint64_t trunks) {
    if (trunks == 0)
        return rocks;
    const auto both = ScatterMix(rocks ^ ScatterMix(trunks));
    return both != 0 ? both : 1;
}

SceneSolids::SceneSolids(const SolidShapes& kit, Stands stands)
    : m_kit_trunks(RockShapesDigest(kit.trunks))
    , m_stands(std::move(stands)) {
    if (!m_stands)
        throw std::invalid_argument("scene solids need their sites");
    auto shapes = std::make_shared<std::vector<body::RockShape>>();
    if (kit.rocks)
        *shapes = *kit.rocks;
    m_first = static_cast<std::uint32_t>(shapes->size());
    const auto trunks = kit.trunks ? kit.trunks : GeneratedTrunkShapes();
    shapes->insert(shapes->end(), trunks->begin(), trunks->end());
    for (std::size_t kind = 0; kind < kBoulderKinds; ++kind)
        shapes->push_back(Boulder(kind));
    m_grown_revision = NextRevision();
    m_grown_shape = static_cast<std::uint32_t>(shapes->size());
    shapes->push_back(GrownShape());
    m_shapes = std::move(shapes);
    m_digest = RockShapesDigest(m_shapes);
}

const Poses& SceneSolids::scenery(int x, int z) const {
    static const Poses kNone;
    const Key cell{CellOf(x), CellOf(z)};
    if (!m_cells.contains(cell)) {
        if (m_cells.size() >= kKeptCells) {
            m_cells.clear();
            m_scenery.clear();
        }
        // A retry after a failed terrain refit must never append a cell's sites twice.
        std::map<Key, Poses> sites;
        for (auto pose : m_stands(cell.first, cell.second)) {
            if (!ValidPosition(pose.origin))
                continue;
            const auto column = ColumnOf(pose.origin);
            // Rounding can put a site on the far edge of its cell. No column draws it twice.
            if (Key{CellOf(column.first), CellOf(column.second)} != cell)
                continue;
            MakeLocal(pose, column);
            pose.shape += m_first;
            sites[column].push_back(pose);
        }
        m_cells.emplace(cell, true);
        m_scenery.merge(sites);
    }
    const auto found = m_scenery.find({x, z});
    return found == m_scenery.end() ? kNone : found->second;
}

body::ColumnRocksPtr SceneSolids::column(int x, int z, const body::ColumnRocksPtr& rocks) const {
    const Key key{x, z};
    if (const auto found = m_columns.find(key); found != m_columns.end())
        return found->second;
    auto solids = std::make_shared<body::ColumnRocks>();
    auto& poses = solids->poses;
    if (rocks)
        poses = rocks->poses;
    const auto append = [&](std::span<const body::RockPose> more, std::size_t limit) {
        const auto kept = more.first(std::min(more.size(), limit));
        poses.insert(poses.end(), kept.begin(), kept.end());
    };
    auto sites = scenery(x, z);
    std::ranges::sort(sites, {}, &body::RockPose::id);
    append(sites, kMaxSceneryPerColumn);
    // Grown columns already have their final order, including ties across the cut.
    if (const auto grown = m_grown_columns.find(key); grown != m_grown_columns.end())
        append(grown->second, kMaxGrownPerColumn);
    body::ColumnRocksPtr result;
    if (rocks && poses.size() == rocks->poses.size()) {
        result = rocks;
    } else if (!poses.empty()) {
        solids->shapes = m_shapes;
        solids->digest = ColumnDigest(m_digest, poses);
        result = std::move(solids);
    }
    if (m_columns.size() >= kKeptColumns)
        m_columns.clear();
    m_columns.emplace(key, result);
    return result;
}

body::RockPose SceneSolids::GrownPose(const GrownTrunk& trunk, Key column) const {
    const body::RockPoseId id{trunk.id, body::RockPoseId::Source::Grown};
    body::RockPose pose{id, m_grown_shape, trunk.base, 0, trunk.radius};
    pose.stretch = trunk.height / (kGrownHeight * trunk.radius);
    MakeLocal(pose, column);
    return pose;
}

void SceneSolids::SetGrown(const std::vector<GrownTrunk>& trunks) {
    std::map<Key, Poses> columns;
    for (const auto& trunk : trunks) {
        if (!trunk.valid())
            continue;
        const auto column = ColumnOf(trunk.base);
        columns[column].push_back(GrownPose(trunk, column));
    }
    for (auto& [column, poses] : columns)
        std::ranges::sort(poses, {}, PoseKey);
    if (columns == m_grown_columns)
        return;
    // A missing column is a removal, just like the last deletion in a sparse edit.
    for (const auto& [column, poses] : m_grown_columns)
        columns.try_emplace(column);
    PublishGrown(columns);
}

std::size_t SceneSolids::ChangeGrown(std::span<const GrownTrunk> gone,
                                     std::span<const GrownTrunk> come) {
    // Copy a column on its first edit. An empty staged column records a removal, so a
    // later edit in the same batch cannot bring its original occupants back.
    std::map<Key, Poses> staged;
    for (const auto& trunk : gone) {
        if (!trunk.valid())
            continue;
        const auto column = ColumnOf(trunk.base);
        auto edit = staged.find(column);
        const bool first = edit == staged.end();
        const auto grown = first ? m_grown_columns.find(column) : edit;
        if (first && grown == m_grown_columns.end())
            continue;
        const auto& poses = grown->second;
        const auto old = GrownPose(trunk, column);
        const auto pose = std::ranges::lower_bound(poses, PoseKey(old), {}, PoseKey);
        if (pose == poses.end() || *pose != old)
            continue;
        const auto index = pose - poses.begin();
        if (first)
            edit = staged.emplace(column, poses).first;
        edit->second.erase(edit->second.begin() + index);
    }
    for (const auto& trunk : come) {
        if (!trunk.valid())
            continue;
        const auto column = ColumnOf(trunk.base);
        const auto pose = GrownPose(trunk, column);
        const auto [edit, first] = staged.try_emplace(column);
        auto& poses = edit->second;
        if (first) {
            if (const auto grown = m_grown_columns.find(column); grown != m_grown_columns.end())
                poses = grown->second;
        }
        poses.insert(std::ranges::lower_bound(poses, PoseKey(pose), {}, PoseKey), pose);
    }
    return PublishGrown(staged);
}

void GrownChange::Compare(int x,
                          int z,
                          std::span<const body::RockPose> before,
                          std::span<const body::RockPose> after) {
    constexpr auto limit = SceneSolids::kMaxGrownPerColumn;
    before = before.first(std::min(limit, before.size()));
    after = after.first(std::min(limit, after.size()));
    std::array<body::RockPose, 2 * limit> changed;
    const auto end = std::ranges::set_symmetric_difference(
                         before, after, changed.begin(), std::less<>{}, PoseKey, PoseKey)
                         .out;
    if (end == changed.begin())
        return;
    columns.emplace_back(x, z);
    const glm::vec3 corner(x * CHUNK_SIZE_X, 0, z * CHUNK_SIZE_Z);
    static const auto shape = GrownShape();
    for (auto it = changed.begin(); it != end; ++it) {
        auto box = body::BoxOf(shape.solids.front(), *it);
        box.center += corner + it->origin;
        // Jolt's capsule extends to the full radius, beyond the equal-area walking box.
        box.half_extents = glm::max(box.half_extents, glm::vec3(it->scale));
        bounds.push_back(box);
    }
}

std::size_t SceneSolids::PublishGrown(Columns& staged) {
    std::erase_if(staged, [&](const auto& entry) {
        const auto old = m_grown_columns.find(entry.first);
        return old == m_grown_columns.end() ? entry.second.empty() : old->second == entry.second;
    });
    if (staged.empty())
        return 0;
    GrownChange change;
    change.previous = m_grown_revision;
    for (const auto& [column, poses] : staged) {
        const auto old = m_grown_columns.find(column);
        std::span<const body::RockPose> before;
        if (old != m_grown_columns.end())
            before = old->second;
        change.Compare(column.first, column.second, before, poses);
    }
    // All allocations are complete. Both maps use the same allocator and integer keys.
    const auto count = staged.size();
    while (!staged.empty()) {
        auto node = staged.extract(staged.begin());
        m_columns.erase(node.key());
        if (node.mapped().empty()) {
            m_grown_columns.erase(node.key());
        } else if (auto it = m_grown_columns.find(node.key()); it != m_grown_columns.end()) {
            it->second.swap(node.mapped());
        } else {
            m_grown_columns.insert(std::move(node));
        }
    }
    if (m_grown_change.previous != 0) {
        m_grown_history[m_grown_history_next] = std::move(m_grown_change);
        m_grown_history_next = (m_grown_history_next + 1) % kGrownHistory;
        m_grown_history_count = std::min(m_grown_history_count + 1, kGrownHistory);
    }
    m_grown_change = std::move(change);
    m_grown_revision = NextRevision();
    return count;
}

bool SceneSolids::GrownBoundsSince(std::uint64_t revision,
                                   std::vector<body::RockBox>& bounds) const {
    if (revision == 0)
        return false; // never published
    if (revision == m_grown_revision)
        return true;
    // Oldest first: the retained history, then the latest change.
    const auto at = [this](std::size_t i) -> const GrownChange& {
        if (i == m_grown_history_count)
            return m_grown_change;
        const auto first =
            (m_grown_history_next + kGrownHistory - m_grown_history_count) % kGrownHistory;
        return m_grown_history[(first + i) % kGrownHistory];
    };
    for (std::size_t first = 0; first <= m_grown_history_count; ++first) {
        if (at(first).previous != revision)
            continue;
        for (auto i = first; i <= m_grown_history_count; ++i)
            bounds.insert(bounds.end(), at(i).bounds.begin(), at(i).bounds.end());
        return true;
    }
    return false;
}

SceneSolidSource WorldSceneSolids(SolidShapes kit) {
    return [kit = std::move(kit)](const Systems::SHIELD_WorldSystem& world) {
        const auto trunks = kit.trunks ? kit.trunks : GeneratedTrunkShapes();
        // Filled at the first query, after the world loaded its biomes and structures.
        auto state = std::make_shared<std::optional<Scenery>>();
        auto stands = [&world, rocks = kit.rocks, trunks, state](int cell_x, int cell_z) {
            if (!*state)
                *state = Scenery{static_cast<std::uint64_t>(world.get_seed()),
                                 ScatterBiomeNames(world),
                                 WorldPlantRules(world),
                                 WorldRockRules(world, rocks),
                                 ScatterWorldQueries(world)};
            Poses poses;
            AddTrees(**state, *trunks, cell_x, cell_z, poses);
            AddBoulders(**state, rocks, trunks->size(), cell_x, cell_z, poses);
            return poses;
        };
        return std::make_shared<SceneSolids>(kit, std::move(stands));
    };
}

} // namespace Luminumbra::World
