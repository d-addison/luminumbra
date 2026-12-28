#include "LooseProps.h"

#include "../body/BodySweep.h"
#include "../core/DeterministicMath.h"
#include "../props/PropCodec.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "GameSession.h"
#include "LoosePropIsland.h"
#include "SimulationTerrain.h"
#include "TerrainSpawn.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>

namespace Luminumbra::world {
namespace {

namespace codec = Props::Codec;
using codec::Reader;
using codec::Require;
using codec::Writer;

constexpr std::uint64_t kMarkerEntity = 1;
constexpr double kMaxCoordinate = 100'000'000.0; // metres
constexpr float kMaxSpeed = 120.0f;
constexpr float kMaxSpin = 1000.0f;
constexpr std::uint32_t kMaxDamageMj = 1'000'000'000;
constexpr std::size_t kRecordBytes = 8 + 1 + 1 + 4 + 8 // kind, state, crack, damage, holder
                                     + 3 * 8 + 4 * 4   // position, rotation
                                     + 3 * 4 + 3 * 4   // velocity, spin
                                     + 8;              // ground
constexpr float kSpawnClearRadius = 24.0f;
constexpr std::size_t kKeptCells = 512;

void Put(Writer& out, double value) {
    Require(std::isfinite(value));
    out.put(std::bit_cast<std::uint64_t>(value));
}
double GetDouble(Reader& in) {
    const auto value = std::bit_cast<double>(in.get<std::uint64_t>());
    Require(std::isfinite(value) && std::abs(value) <= kMaxCoordinate);
    return value;
}
void Put(Writer& out, const glm::dvec3& value) {
    for (int i = 0; i < 3; ++i)
        Put(out, value[i]);
}
void Put(Writer& out, const Systems::PropVector& value) {
    for (const float axis : value)
        out.real(axis);
}
glm::dvec3 GetPoint(Reader& in) {
    const double x = GetDouble(in), y = GetDouble(in), z = GetDouble(in);
    return {x, y, z};
}
Systems::PropVector GetVector(Reader& in) {
    const float x = in.real(), y = in.real(), z = in.real();
    return {x, y, z};
}

bool Unit(const glm::quat& q) {
    return std::abs(glm::dot(q, q) - 1.0f) <= 0.00001f;
}

std::string Encode(const LooseProp& prop) {
    Writer out;
    out.bytes.reserve(kRecordBytes);
    out.put(prop.kind);
    out.put(static_cast<std::uint8_t>(prop.state));
    out.put<std::uint8_t>(prop.cracked ? 1 : 0);
    out.put(prop.damage_mj);
    out.put(prop.holder);
    Put(out, prop.position);
    for (const float q : {prop.rotation.x, prop.rotation.y, prop.rotation.z, prop.rotation.w})
        out.real(q);
    Put(out, PropArray(prop.velocity));
    Put(out, PropArray(prop.spin));
    Put(out, prop.ground);
    return std::move(out.bytes);
}

// Refuses every record that a running world could not have written.
const char* Decode(const ComponentRecord& record, LooseProp& prop) {
    if (!World::ValidPropId(record.entity))
        return "prop id out of range";
    if (record.bytes.size() != kRecordBytes)
        return "wrong prop record size";
    try {
        Reader in{record.bytes};
        prop.id = record.entity;
        prop.kind = in.get<std::uint64_t>();
        const auto state = in.get<std::uint8_t>();
        const auto cracked = in.get<std::uint8_t>();
        prop.state = static_cast<LoosePropState>(state);
        prop.cracked = cracked == 1;
        prop.damage_mj = in.get<std::uint32_t>();
        prop.holder = in.get<std::uint64_t>();
        prop.position = GetPoint(in);
        const float x = in.real(), y = in.real(), z = in.real(), w = in.real();
        prop.rotation = glm::quat(w, x, y, z);
        prop.velocity = PropVec(GetVector(in));
        prop.spin = PropVec(GetVector(in));
        prop.ground = GetDouble(in);
        if (prop.kind == 0 || state > static_cast<std::uint8_t>(LoosePropState::Afloat) ||
            cracked > 1 || prop.damage_mj > kMaxDamageMj)
            return "impossible prop state";
        const bool still = prop.velocity == glm::vec3(0.0f) && prop.spin == glm::vec3(0.0f);
        if (!Unit(prop.rotation) ||
            !(glm::dot(prop.velocity, prop.velocity) <= kMaxSpeed * kMaxSpeed) ||
            !(glm::dot(prop.spin, prop.spin) <= kMaxSpin * kMaxSpin) ||
            (prop.state != LoosePropState::Loose && !still))
            return "impossible prop motion";
        if ((prop.state == LoosePropState::Held && prop.holder == 0) ||
            (prop.state == LoosePropState::Gone && prop.holder != 0))
            return "impossible prop holder";
    } catch (const codec::Invalid&) {
        return "damaged prop record";
    }
    return nullptr;
}

LooseProp FromSite(const World::PropSite& site) {
    LooseProp prop;
    prop.id = site.id;
    prop.kind = site.kind;
    prop.position = site.position;
    prop.rotation = site.rotation;
    prop.ground = site.ground;
    return prop;
}

double Level(const glm::dvec3& v) {
    return std::sqrt(v.x * v.x + v.z * v.z);
}

bool AtRest(LoosePropState state) {
    return state == LoosePropState::Resting || state == LoosePropState::Afloat;
}

std::vector<PropWalker> Walkers(const GameSession& session) {
    std::vector<PropWalker> walkers;
    for (const auto& participant : session.BodyParticipants()) {
        if (participant.key.kind != luminumbra::body::BodyKind::Avatar ||
            session.BodyIsDown(participant.key))
            continue;
        const auto motion = session.BodyParticipantMotion(participant.key);
        const auto* entry = session.BodyRoster().Find(participant.key);
        if (!motion || !entry)
            continue;
        const auto yaw = luminumbra::body::RotationOf(entry->ledger.state().yaw);
        constexpr auto kOne = static_cast<double>(luminumbra::body::kQ30One);
        PropWalker walker;
        walker.body = participant.key.id;
        walker.feet = {motion->position.x, motion->position.y, motion->position.z};
        walker.velocity = {motion->velocity.x, motion->velocity.y, motion->velocity.z};
        walker.forward = {
            static_cast<double>(yaw.s) / kOne, 0.0, static_cast<double>(yaw.c) / kOne};
        if (const auto& plan = session.BodyPlan(); plan && plan->profile) {
            walker.radius = plan->profile->physical.radius_mm / 1000.0;
            walker.height = plan->profile->physical.height_mm / 1000.0;
        }
        walkers.push_back(walker);
    }
    std::ranges::sort(walkers, {}, &PropWalker::body);
    return walkers;
}

PropGroundHit GroundOf(const Systems::SHIELD_WorldSystem& world, const glm::dvec3& from) {
    using Terrain = world::SimulationTerrain;
    constexpr double kLimit = 1048576.0;
    const auto procedural = static_cast<double>(
        world.GetTerrainHeightAt(static_cast<float>(from.x), static_cast<float>(from.z)));
    if (!std::isfinite(procedural) || std::abs(procedural) >= kLimit || std::abs(from.y) >= kLimit)
        return {};
    const auto mm = [](double metres) {
        return static_cast<std::int64_t>(std::floor(metres * 1000.0 + 0.5));
    };
    const auto hit =
        world.ground_object_surface(mm(from.x), mm(from.y), mm(from.z), procedural * 1000.0);
    if (hit.status == Terrain::Status::Surface)
        return {PropGroundHit::Status::Found, static_cast<double>(hit.y_mm) / 1000.0};
    if (hit.status == Terrain::Status::NoSurface)
        return {PropGroundHit::Status::None, 0};
    return {};
}

// The rocks that also stop a player's body (PhysicsSystem's AppendRocks), as the same boxes.
std::vector<PropBlock>
RocksOf(const Systems::SHIELD_WorldSystem& world, const glm::dvec3& center, double radius) {
    namespace Math = Luminumbra::DeterministicMath;
    constexpr double kMargin = 8.0; // from the origin of a rock to its farthest side
    constexpr float kThinnest = 0.01f;
    const auto cell = [](double metres, int size) {
        return static_cast<std::int32_t>(std::floor(metres / size));
    };
    std::vector<PropBlock> blocks;
    const auto add = [&](const luminumbra::body::ColumnRocks& column, const glm::dvec3& corner) {
        for (const auto& pose : column.poses) {
            const double sine = Math::Sin(pose.yaw), cosine = Math::Cos(pose.yaw);
            const float half_sine = Math::Sin(pose.yaw * 0.5f);
            const float half_cosine = Math::Cos(pose.yaw * 0.5f);
            for (const auto& solid : (*column.shapes)[pose.shape].solids) {
                const auto box = luminumbra::body::BoxOf(solid, pose);
                const glm::dvec3 local(box.center);
                PropBlock block;
                block.center = corner + glm::dvec3(pose.origin) +
                               glm::dvec3(cosine * local.x + sine * local.z,
                                          local.y,
                                          cosine * local.z - sine * local.x);
                block.half = glm::max(box.half_extents, glm::vec3(kThinnest));
                block.rotation = glm::normalize(glm::quat(half_cosine, 0.0f, half_sine, 0.0f));
                const auto away = block.center - center;
                if (std::sqrt(glm::dot(away, away)) -
                        std::sqrt(static_cast<double>(glm::dot(block.half, block.half))) <=
                    radius)
                    blocks.push_back(block);
            }
        }
    };
    const double reach = radius + kMargin;
    for (auto x = cell(center.x - reach, CHUNK_SIZE_X); x <= cell(center.x + reach, CHUNK_SIZE_X);
         ++x)
        for (auto z = cell(center.z - reach, CHUNK_SIZE_Z);
             z <= cell(center.z + reach, CHUNK_SIZE_Z);
             ++z)
            if (const auto column = world.collision_rocks(x, z))
                add(*column,
                    {static_cast<double>(x) * CHUNK_SIZE_X,
                     0.0,
                     static_cast<double>(z) * CHUNK_SIZE_Z});
    return blocks;
}

// The same water that SHIELD_WorldSystem::IsUnderwater knows.
std::optional<PropWater>
WaterOf(const Systems::SHIELD_WorldSystem& world, double at_x, double at_z) {
    const auto x = static_cast<float>(at_x), z = static_cast<float>(at_z);
    if (!Systems::SHIELD_WorldSystem::ValidWaterPosition(x, z))
        return std::nullopt;
    if (const auto live = world.ResidentWaterAt(x, z))
        return live->wet() ? std::optional(PropWater{static_cast<double>(live->bed_mm) / 1000.0,
                                                     static_cast<double>(live->level_mm) / 1000.0})
                           : std::nullopt;
    const PropWater water{world.GetTerrainHeightAt(x, z), world.WaterLevelAt(x, z)};
    return std::isfinite(water.bed) && std::isfinite(water.level) && water.level > water.bed
               ? std::optional(water)
               : std::nullopt;
}

PropWorld WorldOf(const Systems::SHIELD_WorldSystem* world, std::span<const PropWalker> walkers) {
    if (!world)
        return {[](const glm::dvec3&) { return PropGroundHit{}; }, walkers};
    PropWorld out{[world](const glm::dvec3& from) { return GroundOf(*world, from); }, walkers};
    if (world->has_collision_rocks())
        out.solids = [world](const glm::dvec3& center, double radius) {
            return RocksOf(*world, center, radius);
        };
    out.water = [world](double x, double z) {
        return WaterOf(*world, x, z);
    };
    return out;
}

// The upright box around a turned prop, along the side of it that is the most level.
luminumbra::body::SolidDescriptor BlockerOf(const LooseProp& prop, const World::PropShape& shape) {
    const glm::dquat turn(prop.rotation);
    glm::dvec3 side(0.0);
    for (const auto& axis : {glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0), glm::dvec3(0, 0, 1)})
        if (const auto way = turn * axis; Level(way) > Level(side) + 0.001)
            side = way;
    side = glm::dvec3(side.x, 0, side.z) / Level(side);
    const auto across = ExtentAlong(shape, prop.rotation, side);
    const auto up = ExtentAlong(shape, prop.rotation, {0, 1, 0});
    const auto along = ExtentAlong(shape, prop.rotation, {-side.z, 0, side.x});
    luminumbra::body::SolidDescriptor solid;
    solid.key = {luminumbra::body::kPropProvider,
                 static_cast<std::uint32_t>(prop.id >> 32),
                 static_cast<std::uint32_t>(prop.id)};
    solid.center = glm::vec3(prop.position + up.center);
    solid.half_extents = glm::vec3(glm::dvec3(across.half, up.half, along.half));
    solid.yaw = Luminumbra::DeterministicMath::Atan2(static_cast<float>(-side.z),
                                                     static_cast<float>(side.x));
    return solid;
}

// Deeper than a body that merely stands against it.
bool Inside(const PropWalker& walker, const luminumbra::body::SolidDescriptor& solid) {
    constexpr double kSkin = 0.05;
    const double core = walker.radius * 2.0 / 3.0;
    const auto way = walker.feet - glm::dvec3(solid.center);
    if (way.y > solid.half_extents.y - kSkin ||
        way.y + walker.height < kSkin - solid.half_extents.y)
        return false;
    const double sine = Luminumbra::DeterministicMath::Sin(solid.yaw);
    const double cosine = Luminumbra::DeterministicMath::Cos(solid.yaw);
    const double x = std::abs(cosine * way.x - sine * way.z) - solid.half_extents.x;
    const double z = std::abs(sine * way.x + cosine * way.z) - solid.half_extents.z;
    return Level({std::max(x, 0.0), 0.0, std::max(z, 0.0)}) < core;
}

using Verb = PropResult (LooseProps::*)(const PropWalker&, const glm::dvec3&);

} // namespace

PropExtent
ExtentAlong(const World::PropShape& shape, const glm::quat& rotation, const glm::dvec3& direction) {
    const auto local = glm::inverse(glm::dquat(rotation)) * direction;
    const glm::dvec3 half = glm::dvec3(shape.high - shape.low) * 0.5;
    return {glm::dquat(rotation) * (glm::dvec3(shape.high + shape.low) * 0.5),
            std::abs(local.x) * half.x + std::abs(local.y) * half.y + std::abs(local.z) * half.z};
}

std::optional<double>
BlockUnder(std::span<const PropBlock> blocks, const glm::dvec3& place, double low, double high) {
    std::optional<double> top;
    for (const auto& block : blocks) {
        const auto local = glm::inverse(glm::dquat(block.rotation)) * (place - block.center);
        const double height = block.center.y + block.half.y;
        if (std::abs(local.x) <= block.half.x && std::abs(local.z) <= block.half.z &&
            height >= low && height <= high && (!top || height > *top))
            top = height;
    }
    return top;
}

std::string_view PropRefusalText(PropRefusal refusal) {
    switch (refusal) {
        case PropRefusal::None:
            return "";
        case PropRefusal::NothingThere:
            return "There is nothing to pick up.";
        case PropRefusal::TooFar:
            return "That is too far away.";
        case PropRefusal::TooHeavy:
            return "That is too heavy to move.";
        case PropRefusal::HandsFull:
            return "Your hands are full.";
        case PropRefusal::Taken:
            return "Somebody else has it.";
        case PropRefusal::NothingHeld:
            return "You are not holding anything.";
        case PropRefusal::Full:
            return "It does not move.";
    }
    return "";
}

// The scatter of the world that is open now.
struct LooseProps::Scatter {
    std::weak_ptr<const Systems::SHIELD_WorldSystem> world;
    std::uint64_t seed = 0;
    World::RockSiteRules rules;
    World::ScatterQueries queries;
};

LooseProps::LooseProps() {
    m_props.reserve(kMaxRecords);
}
LooseProps::~LooseProps() = default;

void LooseProps::SetKinds(World::PropKinds kinds) {
    m_kinds = std::move(kinds);
    ResetSites();
}

bool LooseProps::Register(SessionModuleHost& session, std::string& error) {
    const auto result = session.RegisterModule(kModule, Module());
    if (result != SessionModuleResult::Ok)
        error = "The loose props could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

void LooseProps::ResetSites() const {
    m_scatter.reset();
    m_cells.clear();
}

void LooseProps::OpenForTest(Sites sites) {
    m_test_sites = std::move(sites);
    ResetSites();
    m_adoption = Adoption::Placed;
}

// --- Reading ---

const std::vector<World::PropSite>& LooseProps::Cell(World::PropCell cell) const {
    static const std::vector<World::PropSite> kNone;
    if (!m_kinds || (m_adoption != Adoption::Placed && m_adoption != Adoption::Fresh))
        return kNone;
    std::shared_ptr<const Systems::SHIELD_WorldSystem> world;
    if (!m_test_sites) {
        if (m_session)
            world = m_session->WatchWorldSystem().lock();
        if (!world)
            return kNone;
        if (!m_scatter || m_scatter->world.lock() != world) {
            ResetSites();
            const auto spawn = World::TerrainSpawn(*world);
            m_scatter = std::make_unique<Scatter>(Scatter{
                world,
                static_cast<std::uint64_t>(world->get_seed()),
                {{static_cast<float>(spawn.x), static_cast<float>(spawn.z)}, kSpawnClearRadius},
                World::ScatterWorldQueries(*world)});
        }
    }
    if (const auto found = m_cells.find(cell); found != m_cells.end())
        return found->second;
    if (m_cells.size() >= kKeptCells)
        m_cells.clear();
    return m_cells[cell] =
               m_test_sites
                   ? m_test_sites(cell)
                   : World::PropSites(
                         m_scatter->seed, *m_kinds, m_scatter->rules, m_scatter->queries, cell);
}

const LooseProp* LooseProps::Record(std::uint64_t id) const {
    const auto found = std::ranges::lower_bound(m_props, id, {}, &LooseProp::id);
    return found != m_props.end() && found->id == id ? &*found : nullptr;
}

std::optional<LooseProp> LooseProps::Find(std::uint64_t id) const {
    if (const auto* record = Record(id))
        return record->state == LoosePropState::Gone ? std::nullopt : std::optional(*record);
    if (!World::ValidPropId(id) || World::PropPieceOf(id) != 0)
        return std::nullopt;
    for (const auto& site : Cell(World::PropCellOf(id)))
        if (site.id == id)
            return FromSite(site);
    return std::nullopt;
}

const World::PropShape* LooseProps::ShapeOf(const LooseProp& prop) const {
    const auto* kind = m_kinds ? m_kinds->Find(prop.kind) : nullptr;
    return kind ? kind->Shape(World::PropPieceOf(prop.id)) : nullptr;
}

glm::dvec3 LooseProps::CenterOf(const LooseProp& prop) const {
    const auto* shape = ShapeOf(prop);
    return shape ? prop.position + glm::dvec3(prop.rotation * shape->center) : prop.position;
}

std::vector<LooseProp> LooseProps::Near(const glm::dvec3& center, double radius) const {
    std::vector<LooseProp> out;
    if (!(radius >= 0 && radius <= 1024))
        return out;
    const auto add = [&](const LooseProp& prop) {
        const auto away = CenterOf(prop) - center;
        if (prop.state != LoosePropState::Gone && ShapeOf(prop) &&
            glm::dot(away, away) <= radius * radius)
            out.push_back(prop);
    };
    // An origin can be a little outside the cell that its centre is in.
    constexpr double kMargin = 4.0;
    const auto low = World::PropCellAt(center.x - radius - kMargin, center.z - radius - kMargin);
    const auto high = World::PropCellAt(center.x + radius + kMargin, center.z + radius + kMargin);
    for (auto x = low.x; x <= high.x; ++x)
        for (auto z = low.z; z <= high.z; ++z)
            for (const auto& site : Cell({x, z}))
                if (!Record(site.id))
                    add(FromSite(site));
    for (const auto& prop : m_props)
        add(prop);
    std::ranges::sort(out, {}, &LooseProp::id);
    return out;
}

std::optional<LooseProp> LooseProps::NearestTo(const glm::dvec3& aim) const {
    std::optional<LooseProp> best;
    double least = 0;
    for (const auto& prop : Near(aim, 8.0)) {
        const auto away = CenterOf(prop) - aim;
        const double distance = std::sqrt(glm::dot(away, away));
        const double reach = std::max(0.6, ShapeOf(prop)->reach + 0.2);
        if (distance <= reach && (!best || distance < least)) {
            best = prop;
            least = distance;
        }
    }
    return best;
}

std::optional<LooseProp> LooseProps::HeldBy(std::uint64_t body) const {
    if (body != 0)
        for (const auto& prop : m_props)
            if (prop.holder == body)
                return prop;
    return std::nullopt;
}

std::vector<luminumbra::body::SolidDescriptor>
LooseProps::Blockers(std::span<const PropWalker> walkers) const {
    constexpr double kRange = 8.0;
    std::map<std::uint64_t, std::pair<double, luminumbra::body::SolidDescriptor>> found;
    for (const auto& walker : walkers)
        for (const auto& prop : Near(walker.feet, kRange)) {
            const auto& shape = *ShapeOf(prop);
            if (shape.Kilograms() <= kPushKg || prop.holder != 0)
                continue;
            const auto way = CenterOf(prop) - walker.feet;
            const double distance = glm::dot(way, way);
            const auto [entry, added] =
                found.try_emplace(prop.id, distance, luminumbra::body::SolidDescriptor{});
            if (added)
                entry->second.second = BlockerOf(prop, shape);
            entry->second.first = std::min(entry->second.first, distance);
        }
    std::erase_if(found, [&](const auto& entry) {
        return std::ranges::any_of(
            walkers, [&](const PropWalker& walker) { return Inside(walker, entry.second.second); });
    });
    std::vector<std::pair<double, luminumbra::body::SolidDescriptor>> nearest;
    for (const auto& [id, entry] : found)
        nearest.push_back(entry);
    std::ranges::stable_sort(nearest, {}, [](const auto& entry) { return entry.first; });
    nearest.resize(std::min(nearest.size(), kMaxBlockers));
    std::vector<luminumbra::body::SolidDescriptor> solids;
    solids.reserve(nearest.size());
    for (const auto& entry : nearest)
        solids.push_back(entry.second);
    return solids;
}

std::vector<PropBox> LooseProps::Boxes(const glm::dvec3& center, double radius) const {
    std::vector<PropBox> out;
    for (const auto& prop : Near(center, radius))
        if (const auto* shape = ShapeOf(prop); shape && prop.holder == 0)
            out.push_back({prop.id, BlockerOf(prop, *shape), shape->Kilograms()});
    return out;
}

void LooseProps::PublishBlockers(GameSession& session) {
    auto* physics = session.GetPhysicsSystem();
    if (!physics)
        return;
    for (const auto& key : m_blockers)
        physics->remove_collision_solid(key);
    m_blockers.clear();
    const auto walkers = Walkers(session);
    for (const auto& solid : Blockers(walkers))
        if (physics->register_collision_solid(solid))
            m_blockers.push_back(solid.key);
}

// --- Records ---

LooseProp* LooseProps::Insert(const LooseProp& prop) {
    if (m_props.size() >= kMaxRecords)
        return nullptr;
    return &*m_props.insert(std::ranges::lower_bound(m_props, prop.id, {}, &LooseProp::id), prop);
}

LooseProp* LooseProps::Touch(std::uint64_t id) {
    if (const auto* record = Record(id))
        return record->state == LoosePropState::Gone ? nullptr : const_cast<LooseProp*>(record);
    const auto prop = Find(id);
    return prop ? Insert(*prop) : nullptr;
}

LooseProps::Island* LooseProps::IslandOf(std::uint64_t id) {
    for (const auto& island : m_islands)
        if (island->kinds.contains(id))
            return island.get();
    return nullptr;
}

void LooseProps::CloseIslandOf(std::uint64_t id) {
    // The records already hold every pose, so a closed island loses nothing.
    std::erase_if(m_islands, [&](const auto& island) {
        if (!island->kinds.contains(id))
            return false;
        if (m_listener)
            m_listener->OnPropIslandClosed(island->serial);
        return true;
    });
}

void LooseProps::CloseAllIslands() {
    if (m_listener)
        for (const auto& island : m_islands)
            m_listener->OnPropIslandClosed(island->serial);
    m_islands.clear();
}

// The solver does not wake what stood on a prop that somebody took away.
void LooseProps::WakeAbove(const LooseProp& prop) {
    std::vector<LooseProp> supports{prop};
    while (!supports.empty()) {
        const auto below = supports.back();
        supports.pop_back();
        const auto* base = ShapeOf(below);
        if (!base)
            continue;
        const auto center = CenterOf(below);
        for (const auto& other : Near(center, base->reach + 2.0)) {
            const auto away = CenterOf(other) - center;
            if (!AtRest(other.state) || other.id == below.id || away.y < 0.05 ||
                Level(away) > base->reach + ShapeOf(other)->reach + 0.05 ||
                away.y > base->reach + ShapeOf(other)->reach + 0.05)
                continue;
            if (auto* record = Touch(other.id)) {
                CloseIslandOf(other.id);
                record->state = LoosePropState::Loose;
                supports.push_back(*record);
            }
        }
    }
}

// --- Actions ---

void LooseProps::ReportHands(PropHandling what, const LooseProp& prop, std::uint64_t body) {
    if (m_listener)
        m_listener->OnPropHands({what,
                                 prop.id,
                                 body,
                                 CenterOf(prop),
                                 what == PropHandling::Thrown ? glm::length(prop.velocity) : 0.0f});
}

PropResult LooseProps::PickUp(const PropWalker& hand, const glm::dvec3& aim) {
    const auto found = NearestTo(aim);
    if (!found)
        return {PropRefusal::NothingThere};
    if (HeldBy(hand.body))
        return {PropRefusal::HandsFull, found->id};
    const auto away = CenterOf(*found) - hand.feet;
    if (!(glm::dot(away, away) <= kHandReach * kHandReach))
        return {PropRefusal::TooFar, found->id};
    if (found->holder != 0)
        return {PropRefusal::Taken, found->id};
    const double mass = ShapeOf(*found)->Kilograms();
    if (mass > kDragKg)
        return {PropRefusal::TooHeavy, found->id};
    auto* prop = Touch(found->id);
    if (!prop)
        return {PropRefusal::Full, found->id};
    CloseIslandOf(prop->id);
    const auto before = *prop;
    prop->holder = hand.body;
    if (mass <= kCarryKg) {
        prop->state = LoosePropState::Held;
        prop->velocity = prop->spin = glm::vec3(0.0f);
        WakeAbove(before);
    }
    ReportHands(
        mass <= kCarryKg ? PropHandling::PickedUp : PropHandling::DragStarted, before, hand.body);
    return {PropRefusal::None, before.id};
}

PropResult LooseProps::Release(const PropWalker& hand, const glm::dvec3& aim) {
    const auto held = HeldBy(hand.body);
    if (!held)
        return {PropRefusal::NothingHeld};
    CloseIslandOf(held->id);
    auto* prop = Touch(held->id);
    prop->holder = 0;
    if (prop->state != LoosePropState::Held) {
        ReportHands(PropHandling::DragStopped, *prop, hand.body);
        return {PropRefusal::None, held->id};
    }
    prop->state = LoosePropState::Loose;
    const auto* shape = ShapeOf(*prop);
    if (!shape)
        return {PropRefusal::None, held->id};
    constexpr double kSetDownReach = 1.6;
    if (Level(aim - hand.feet) <= kSetDownReach) {
        const auto extent = ExtentAlong(*shape, prop->rotation, {0, 1, 0});
        const double floor = std::clamp(aim.y, hand.feet.y - 1.0, hand.feet.y + 1.3) + 0.02;
        prop->position = {aim.x - extent.center.x,
                          floor + extent.half - extent.center.y,
                          aim.z - extent.center.z};
        ReportHands(PropHandling::SetDown, *prop, hand.body);
        return {PropRefusal::None, held->id};
    }
    const auto way = aim - CenterOf(*prop);
    const double distance = std::sqrt(glm::dot(way, way));
    const double speed = std::min(9.0, 90.0 / shape->Kilograms());
    if (distance > 0.001)
        prop->velocity = glm::vec3(way * (speed / distance) + glm::dvec3(0, 2, 0));
    ReportHands(PropHandling::Thrown, *prop, hand.body);
    return {PropRefusal::None, held->id};
}

PropResult LooseProps::Strike(const PropWalker& hand, const glm::dvec3& aim) {
    const auto found = NearestTo(aim);
    if (!found || found->holder == hand.body)
        return {PropRefusal::NothingThere};
    const auto way = CenterOf(*found) - hand.feet;
    if (!(Level(way) <= kStrikeReach && std::abs(way.y) <= kStrikeReach))
        return {PropRefusal::TooFar, found->id};
    if (found->holder != 0)
        return {PropRefusal::Taken, found->id};
    auto* prop = Touch(found->id);
    if (!prop)
        return {PropRefusal::Full, found->id};
    constexpr double kBlow = 50.0;    // joules
    constexpr double kShove = 30.0;   // N s
    constexpr double kMaxShove = 4.0; // m/s
    CloseIslandOf(prop->id);
    prop->state = LoosePropState::Loose;
    const double level = Level(way);
    if (level > 0.001) {
        const double speed = std::min(kMaxShove, kShove / ShapeOf(*prop)->Kilograms());
        const auto pushed =
            glm::dvec3(prop->velocity) + glm::dvec3(way.x, 0, way.z) * (speed / level);
        const double total = std::sqrt(glm::dot(pushed, pushed));
        prop->velocity = glm::vec3(total > 40.0 ? pushed * (40.0 / total) : pushed);
    }
    WakeAbove(*prop);
    Damage(found->id, kBlow);
    return {PropRefusal::None, found->id};
}

void LooseProps::Drop(std::uint64_t body) {
    if (body == 0)
        return;
    for (auto& prop : m_props) {
        if (prop.holder != body)
            continue;
        prop.holder = 0;
        if (prop.state == LoosePropState::Held)
            prop.state = LoosePropState::Loose;
    }
}

// --- State ---

LooseProps::Adoption LooseProps::Decide() const {
    if (m_adoption != Adoption::Unknown)
        return m_adoption;
    // A world that was made before props, or without them, stays without them.
    return m_kinds && m_session && !m_session->RestoredWorldSnapshot() ? Adoption::Fresh
                                                                       : Adoption::Empty;
}

void LooseProps::Decode(std::span<const ComponentRecord> records) noexcept {
    const bool marked = !records.empty() && records.front().entity == kMarkerEntity;
    const auto props = marked ? records.subspan(1) : records;
    // The same records again, after the islands of a checkpoint, leave the islands alone.
    bool same =
        m_restored && marked == (m_adoption == Adoption::Placed) && props.size() == m_props.size();
    for (std::size_t i = 0; same && i < props.size(); ++i) {
        LooseProp prop;
        same = world::Decode(props[i], prop) == nullptr && prop == m_props[i];
    }
    if (same)
        return;
    m_restored = false;
    CloseAllIslands();
    m_next_island = 1;
    ResetSites();
    m_props.clear();
    m_adoption = marked ? Adoption::Placed : Adoption::Unknown;
    for (const auto& record : props) {
        LooseProp prop;
        if (m_props.size() < kMaxRecords && world::Decode(record, prop) == nullptr)
            m_props.push_back(prop);
    }
}

ComponentCodec LooseProps::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes =
        (kMaxRecords + 1) * (kRecordBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        const auto& own = *static_cast<const LooseProps*>(state);
        // Says that this world has props, also the ones that nobody touched.
        if (own.m_adoption == Adoption::Placed)
            out.push_back({kMarkerEntity, std::string(1, '\1')});
        for (const auto& prop : own.m_props)
            out.push_back({prop.id, Encode(prop)});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        if (records.empty())
            return true;
        if (records.size() > kMaxRecords + 1 || records.front().entity != kMarkerEntity ||
            records.front().bytes != std::string_view("\1", 1)) {
            reason = "loose props without their world";
            return false;
        }
        for (const auto& record : records.subspan(1)) {
            LooseProp prop;
            if (const char* refusal = world::Decode(record, prop)) {
                reason = refusal;
                return false;
            }
        }
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            static_cast<LooseProps*>(state)->Decode(records);
        };
    return codec;
}

bool LooseProps::SceneOf(Island& island) const {
    if (!m_kinds)
        return false;
    island.scene.floor_material_id = World::kPropSoil;
    for (auto& body : island.scene.bodies) {
        const auto* kind = m_kinds->Find(island.kinds.at(body.id));
        const auto* shape = kind ? kind->Shape(World::PropPieceOf(body.id)) : nullptr;
        if (!shape)
            return false;
        body.group = body.part = body.id;
        body.mass_g = body.part_mass_g = shape->mass_g;
        body.solids = shape->solids;
    }
    for (auto& obstacle : island.scene.obstacles)
        obstacle.material_id = World::kPropRock;
    return true;
}

bool LooseProps::Capture(std::string& bytes) const {
    try {
        Writer out;
        out.put(static_cast<std::uint8_t>(Decide()));
        out.put(m_next_island);
        out.count(m_islands.size(), kMaxIslands);
        for (const auto& island : m_islands) {
            out.put(island->serial);
            out.put(island->lead);
            Put(out, island->origin);
            out.put(island->age);
            out.real(island->scene.floor_y);
            Put(out, island->scene.floor_normal);
            out.count(island->scene.obstacles.size(), Systems::PropIsland::kObstacles);
            for (const auto& obstacle : island->scene.obstacles) {
                Put(out, obstacle.center);
                Put(out, obstacle.half_extent);
                for (const float q : obstacle.rotation)
                    out.real(q);
            }
            out.count(island->scene.bodies.size(), kMaxIslandBodies);
            for (const auto& body : island->scene.bodies) {
                out.put(body.id);
                out.put(island->kinds.at(body.id));
                Put(out, body.position);
                for (const float q : body.rotation)
                    out.real(q);
                Put(out, body.velocity);
                Put(out, body.spin);
                out.put<std::uint8_t>(body.asleep ? 1 : 0);
            }
            const auto solver = island->solver->Capture();
            if (solver.empty())
                return false;
            out.blob(solver, SessionModuleState::kMaxBytes);
        }
        if (out.bytes.size() > SessionModuleState::kMaxBytes)
            return false;
        bytes = std::move(out.bytes);
        return true;
    } catch (const codec::Invalid&) {
        return false;
    }
}

bool LooseProps::Restore(std::string_view bytes) {
    try {
        Reader in{bytes};
        const auto adoption = in.get<std::uint8_t>();
        Require(adoption > static_cast<std::uint8_t>(Adoption::Unknown) &&
                adoption <= static_cast<std::uint8_t>(Adoption::Placed));
        const auto next = in.get<std::uint64_t>();
        std::vector<std::unique_ptr<Island>> islands;
        const auto count = in.count(kMaxIslands);
        std::uint64_t last = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            auto island = std::make_unique<Island>();
            island->serial = in.get<std::uint64_t>();
            Require(island->serial > last && island->serial < next);
            last = island->serial;
            island->lead = in.get<std::uint64_t>();
            island->origin = GetPoint(in);
            island->age = in.get<std::uint64_t>();
            island->scene.floor_y = in.real();
            island->scene.floor_normal = GetVector(in);
            island->scene.obstacles.resize(in.count(Systems::PropIsland::kObstacles));
            for (auto& obstacle : island->scene.obstacles) {
                obstacle.center = GetVector(in);
                obstacle.half_extent = GetVector(in);
                for (float& q : obstacle.rotation)
                    q = in.real();
            }
            const auto bodies = in.count(kMaxIslandBodies);
            for (std::uint32_t b = 0; b < bodies; ++b) {
                Systems::PropBody body;
                body.id = in.get<std::uint64_t>();
                const auto kind = in.get<std::uint64_t>();
                Require(World::ValidPropId(body.id) && island->kinds.emplace(body.id, kind).second);
                body.position = GetVector(in);
                for (float& q : body.rotation)
                    q = in.real();
                body.velocity = GetVector(in);
                body.spin = GetVector(in);
                const auto asleep = in.get<std::uint8_t>();
                Require(asleep <= 1);
                body.asleep = asleep == 1;
                island->scene.bodies.push_back(std::move(body));
            }
            Require(island->kinds.contains(island->lead) && SceneOf(*island));
            for (const auto& [id, kind] : island->kinds) {
                const auto* record = Record(id);
                Require(record && record->kind == kind);
                for (const auto& other : islands)
                    Require(!other->kinds.contains(id));
            }
            const auto solver = in.blob(SessionModuleState::kMaxBytes);
            const auto saved = Systems::PropIsland::Inspect(solver, island->scene.obstacles.size());
            Require(saved && saved->tick == island->age);
            island->solver = std::make_unique<Systems::PropIsland>();
            Require(island->solver->Restore(island->scene, m_kinds->Materials(), solver));
            islands.push_back(std::move(island));
        }
        Require(in.bytes.empty());
        // A world that has records is one that has props.
        const auto adopted = static_cast<Adoption>(adoption);
        Require(m_adoption != Adoption::Placed || adopted == Adoption::Placed);
        Require(m_adoption == Adoption::Placed || adopted != Adoption::Placed);
        m_adoption = adopted;
        m_next_island = next;
        CloseAllIslands();
        m_islands = std::move(islands);
        m_restored = true;
        return true;
    } catch (const codec::Invalid&) {
        return false;
    }
}

// --- Module ---

SessionModule LooseProps::Module() {
    SessionModule module;
    module.state = this;
    module.reports_plant_edits = true;
    module.components = {Codec()};
    module.content_digest = m_kinds ? m_kinds->digest : 0;
    module.grown_changed = [](void* state, const World::GrownChange& change) noexcept {
        static_cast<LooseProps*>(state)->TrunksChanged(change);
    };
    module.start = [](void* state, GameSession& session, ModuleRegistry&) noexcept {
        static_cast<LooseProps*>(state)->m_session = &session;
        return true;
    };
    module.stop = [](void* state, GameSession& session) noexcept {
        auto& own = *static_cast<LooseProps*>(state);
        if (auto* physics = session.GetPhysicsSystem())
            for (const auto& key : own.m_blockers)
                physics->remove_collision_solid(key);
        own.m_blockers.clear();
        own.m_session = nullptr;
        own.ResetSites();
    };
    // After every body of this tick has moved.
    module.tasks = {{.id = "loose_props.step",
                     .phase = "Completion",
                     .state = this,
                     .run =
                         [](void* state, const SessionTaskContext& context) {
                             const auto world = context.session.WatchWorldSystem().lock();
                             const auto walkers = Walkers(context.session);
                             static_cast<LooseProps*>(state)->Advance(
                                 context.tick, WorldOf(world.get(), walkers));
                         }},
                    // Before the bodies move. They must see the heavy props of this tick.
                    {.id = "loose_props.block",
                     .phase = "Admission",
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         static_cast<LooseProps*>(state)->PublishBlockers(context.session);
                     }}};
    module.checkpoint =
        SessionModuleState{.version = kComponentVersion,
                           .max_bytes = SessionModuleState::kMaxBytes,
                           .state = this,
                           .capture =
                               [](const void* state, std::string& bytes) {
                                   return static_cast<const LooseProps*>(state)->Capture(bytes);
                               },
                           .restore =
                               [](void* state, std::string_view bytes) {
                                   return static_cast<LooseProps*>(state)->Restore(bytes);
                               }};
    // For a player alone in a world. Players of a shared world act through SessionActions,
    // which knows who asks.
    const auto verb = [this](const char* name, const char* description, auto run) {
        Commands::Definition command;
        command.name = name;
        command.description = description;
        for (const char* axis : {"x", "y", "z"})
            command.arguments.push_back({.name = axis,
                                         .type = Commands::ArgumentType::Float,
                                         .minimum = -2'000'000.0f,
                                         .maximum = 2'000'000.0f});
        command.authority = Commands::Authority::Authoritative;
        command.state = this;
        command.execute = run;
        return command;
    };
    static constexpr auto act = [](void* state, const Commands::Invocation& call, Verb action) {
        auto& own = *static_cast<LooseProps*>(state);
        const auto walkers = own.m_session ? Walkers(*own.m_session) : std::vector<PropWalker>{};
        if (walkers.size() != 1)
            return Commands::Result{Commands::Status::Unavailable,
                                    "This works only for a player alone in a world"};
        const glm::dvec3 aim{std::get<float>(call.arguments[0]),
                             std::get<float>(call.arguments[1]),
                             std::get<float>(call.arguments[2])};
        const auto result = (own.*action)(walkers.front(), aim);
        if (!result.ok())
            return Commands::Result{Commands::Status::Failed,
                                    std::string(PropRefusalText(result.refusal))};
        return Commands::Result{Commands::Status::Ok, "Prop " + std::to_string(result.id)};
    };
    module.commands = {
        verb(
            "prop.pick_up",
            "Take or drag the prop at a place",
            +[](void* state, const Commands::Invocation& call) {
                return act(state, call, &LooseProps::PickUp);
            }),
        verb(
            "prop.throw",
            "Set the held prop down at a near place, or throw it at a far one",
            +[](void* state, const Commands::Invocation& call) {
                return act(state, call, &LooseProps::Release);
            }),
        verb(
            "prop.strike",
            "Hit the prop at a place",
            +[](void* state, const Commands::Invocation& call) {
                return act(state, call, &LooseProps::Strike);
            }),
    };
    return module;
}

} // namespace Luminumbra::world
