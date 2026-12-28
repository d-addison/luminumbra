#include "WorldContainers.h"

#include "../components/SimulationIdentityComponent.h"
#include "../core/DeterministicRng.h"
#include "../core/Log.h"
#include "../game/ItemCatalogue.h"
#include "../simulation/SimulationIdentity.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "BodyPacks.h"
#include "GameSession.h"
#include "LooseProps.h"
#include "StructurePlacement.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <unordered_set>
#include <utility>

namespace Luminumbra::world {
namespace {

namespace body = luminumbra::body;
using Containers::ContainerComponent;
using Containers::Refusal;

constexpr std::size_t kRecordBytes = 8 + 2 * 4 + 3 * 4 + 1;
constexpr std::uint64_t kPlacingTicks = 30;
// Around a container, so that it never appears inside of anybody.
constexpr double kClearOfBodies = 1.5; // metres
constexpr double kNear = 16.0;         // metres, past the reach of any container
constexpr float kLevelGround = 0.35f;  // metres between the corners of its place
constexpr std::int64_t kStepMm = 300;
// Two containers beside one structure keep this far apart (on both axes).
constexpr std::int32_t kApartMm = 2000;
// Wet probes that are searched in a waterside cell. This only bounds the work of one lookup; it
// never changes which place a cell has. (The cells per pass are `BankLookups`.)
constexpr std::size_t kBankProbesSearched = 3;
constexpr std::uint32_t kTagMask = (1u << 14) - 1;

void Put(std::string& bytes, std::uint64_t value, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i)
        bytes.push_back(static_cast<char>(static_cast<unsigned char>(value >> (8 * i))));
}

std::uint64_t Get(std::string_view bytes, std::size_t& at, std::size_t size) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < size; ++i)
        value |= std::uint64_t{static_cast<unsigned char>(bytes[at + i])} << (8 * i);
    at += size;
    return value;
}

std::string Encode(const PlacedContainer& placed) {
    std::string bytes;
    bytes.reserve(kRecordBytes);
    Put(bytes, placed.identity, 8);
    for (const auto axis : placed.site)
        Put(bytes, static_cast<std::uint32_t>(axis), 4);
    for (const auto axis : placed.position_mm)
        Put(bytes, static_cast<std::uint32_t>(axis), 4);
    Put(bytes, placed.quarter_turns, 1);
    return bytes;
}

// Refuses every record that a running world could not have written.
const char* Decode(const ComponentRecord& record, PlacedContainer& placed) {
    if (record.entity == 0 || record.entity > WorldContainers::kMaxContainers)
        return "container id out of range";
    if (record.bytes.size() != kRecordBytes)
        return "wrong container record size";
    const std::string_view bytes = record.bytes;
    std::size_t at = 0;
    placed.id = static_cast<std::uint32_t>(record.entity);
    placed.identity = Get(bytes, at, 8);
    if (!simulation::IsValidSimulationId(placed.identity))
        return "container identity out of range";
    const auto axis = [&](std::int32_t& value) {
        value = static_cast<std::int32_t>(static_cast<std::uint32_t>(Get(bytes, at, 4)));
        return value >= -WorldContainers::kMaxCoordinateMm &&
               value <= WorldContainers::kMaxCoordinateMm;
    };
    if (!std::ranges::all_of(placed.site, axis) || !std::ranges::all_of(placed.position_mm, axis))
        return "container position out of range";
    placed.quarter_turns = static_cast<std::uint8_t>(Get(bytes, at, 1));
    return placed.quarter_turns < 4 ? nullptr : "container is turned too far";
}

// A save of the most containers the world places, each as large as a record can be, with its
// header and checksum, still fits the persisted container state limit.
static_assert(WorldContainers::kMaxContainers * Containers::kMaxPersistedRecordBytes + 4 + 2 + 4 +
                  8 <=
              Containers::kMaxPersistedBytes);

std::int64_t Millimetres(float metres) {
    // Exact in double for every float, and rounded without the rounding mode.
    return static_cast<std::int64_t>(std::floor(static_cast<double>(metres) * 1000.0 + 0.5));
}

struct Walker {
    body::BodyKey key;
    std::array<std::int64_t, 3> feet_mm{};
};

std::optional<Walker> WalkerOf(const GameSession& session, const body::BodyKey& key) {
    const auto motion = session.BodyParticipantMotion(key);
    if (!motion)
        return std::nullopt;
    const auto& at = motion->position;
    return Walker{key, {Millimetres(at.x), Millimetres(at.y), Millimetres(at.z)}};
}

std::vector<Walker> Walkers(const GameSession& session) {
    std::vector<Walker> walkers;
    for (const auto& participant : session.BodyParticipants())
        if (participant.key.kind == body::BodyKind::Avatar && !session.BodyIsDown(participant.key))
            if (const auto walker = WalkerOf(session, participant.key))
                walkers.push_back(*walker);
    return walkers;
}

Containers::Actor ActorOf(const Walker& walker) {
    return {walker.feet_mm[0], walker.feet_mm[1], walker.feet_mm[2]};
}

double LevelDistance(const Walker& walker, const PlacedContainer& placed) {
    const double x = static_cast<double>(walker.feet_mm[0] - placed.position_mm[0]) * 0.001;
    const double z = static_cast<double>(walker.feet_mm[2] - placed.position_mm[2]) * 0.001;
    return std::sqrt(x * x + z * z);
}

// The hand as a store of one place, with an item in it or without.
Containers::ItemStore Hand(const std::string& item = {}, Containers::ItemState state = {}) {
    constexpr auto kAny = std::uint64_t{std::numeric_limits<std::uint32_t>::max()};
    auto hand = Containers::MakeStore(1, kAny, kAny);
    if (!item.empty()) {
        hand.slots.front() = {item, 1, state};
    }
    return hand;
}

ContainerAnswer AnswerOf(Refusal refusal) {
    switch (refusal) {
        case Refusal::None:
            return ContainerAnswer::Done;
        case Refusal::OutOfReach:
            return ContainerAnswer::TooFar;
        case Refusal::Busy:
        case Refusal::NotOpen:
        case Refusal::Locked:
            return ContainerAnswer::NotOpen;
        case Refusal::InvalidSlot:
        case Refusal::SlotEmpty:
        case Refusal::NotEnoughItems:
            return ContainerAnswer::NothingThere;
        case Refusal::NoRoom:
        case Refusal::MassLimit:
        case Refusal::VolumeLimit:
            return ContainerAnswer::NoRoom;
        case Refusal::UnknownItem:
        case Refusal::FilterRejected:
            return ContainerAnswer::Refused;
        default:
            return ContainerAnswer::Unavailable;
    }
}

struct Spot {
    std::array<std::int32_t, 3> position_mm{};
    std::uint8_t quarter_turns = 0;
};

// The lowest corner of a one-metre place around (middle_x, middle_z) when its four corners are
// above the sea and no further apart than kLevelGround; nothing otherwise.
std::optional<float>
LevelGround(const Systems::SHIELD_WorldSystem& world, float middle_x, float middle_z) {
    float low = std::numeric_limits<float>::max(), high = -low;
    for (const float dx : {-0.5f, 0.5f}) {
        for (const float dz : {-0.5f, 0.5f}) {
            const float ground = world.GetTerrainHeightAt(middle_x + dx, middle_z + dz);
            low = (std::min)(low, ground);
            high = (std::max)(high, ground);
        }
    }
    if (!(low >= SEA_LEVEL) || !(high - low <= kLevelGround))
        return std::nullopt;
    return low;
}

// Level, dry ground beside the structure, as near to its middle as there is any, and not within
// two metres of the places in `apart` (the spots of the containers of earlier rows). Only the
// seed decides, so every world finds the same place whatever has been dug since.
std::optional<Spot> SpotBeside(const Systems::SHIELD_WorldSystem& world,
                               const World::StructureTemplatePool& pool,
                               const World::StructureSite& site,
                               const std::vector<Spot>& apart = {}) {
    const auto key = [](std::int64_t x, std::int64_t z) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
               static_cast<std::uint32_t>(z);
    };
    std::unordered_set<std::uint64_t> built;
    for (const auto& voxel : world.AssembleSite(pool, site))
        built.insert(key(voxel.position.x, voxel.position.z));
    if (built.empty())
        return std::nullopt;
    const auto free = [&](int x, int z) {
        for (int dx = -1; dx <= 1; ++dx)
            for (int dz = -1; dz <= 1; ++dz)
                if (built.contains(key(x + dx, z + dz)))
                    return false;
        return true;
    };
    for (int ring = 1; ring <= pool.footprint_radius + 3; ++ring) {
        const int around = 8 * ring;
        const int first = static_cast<int>(site.site_seed % static_cast<std::uint64_t>(around));
        for (int step = 0; step < around; ++step) {
            const int at = (first + step) % around;
            const int side = at / (2 * ring), along = at % (2 * ring) - ring;
            // From the middle outwards: +Z, +X, -Z, -X.
            const std::array<std::array<int, 2>, 4> cells{
                {{along, ring}, {ring, -along}, {-along, -ring}, {-ring, along}}};
            const auto cell = cells[static_cast<std::size_t>(side)];
            const int x = site.origin.x + cell[0], z = site.origin.z + cell[1];
            if (!free(x, z))
                continue;
            const float middle_x = static_cast<float>(x) + 0.5f;
            const float middle_z = static_cast<float>(z) + 0.5f;
            const auto low = LevelGround(world, middle_x, middle_z);
            if (!low)
                continue;
            const Spot spot{{static_cast<std::int32_t>(Millimetres(middle_x)),
                             static_cast<std::int32_t>(Millimetres(*low)),
                             static_cast<std::int32_t>(Millimetres(middle_z))},
                            static_cast<std::uint8_t>(side)};
            if (std::ranges::any_of(apart, [&](const Spot& other) {
                    return std::abs(other.position_mm[0] - spot.position_mm[0]) < kApartMm &&
                           std::abs(other.position_mm[2] - spot.position_mm[2]) < kApartMm;
                }))
                continue;
            return spot;
        }
    }
    return std::nullopt;
}

// The generated river water of the world. GeneratedWaterAt and GetTerrainHeightAt compute lakes
// deterministically on demand, so the answer depends only on the seed and coordinates, never on
// which cells a machine happens to have cached.
struct RiverView {
    const Systems::SHIELD_WorldSystem& world;

    // Water of a river stands above the ground here.
    bool Wet(float x, float z) const {
        const auto water = world.GeneratedWaterAt(x, z);
        return water.source == Systems::SHIELD_WorldSystem::WaterSource::River &&
               water.level > world.GetTerrainHeightAt(x, z);
    }
    // No water of any kind stands above the ground here.
    bool Dry(float x, float z) const {
        return world.GeneratedWaterAt(x, z).level <= world.GetTerrainHeightAt(x, z);
    }
};

// The one place of a waterside cell, or none. The seed and the cell decide and nothing else: not
// which player came near first, from where, what is cached, or what has been dug or flooded since.
BankSearch FindBank(const Systems::SHIELD_WorldSystem& world,
                    const luminumbra::game::ContainerBank& rule,
                    std::int32_t cell_x,
                    std::int32_t cell_z,
                    Spot& found) {
    const RiverView water{world};
    const std::int64_t per = rule.cell_m / rule.probe_m;
    auto rng = luminumbra::core::DeterministicRng::for_module(
        static_cast<std::uint64_t>(world.get_seed()),
        "luminumbra",
        "river_bank",
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_x)) << 32) |
            static_cast<std::uint32_t>(cell_z),
        0);
    const auto first =
        static_cast<std::int64_t>(rng.next_u64() % static_cast<std::uint64_t>(per * per));
    const int reach = static_cast<int>(rule.reach_m);
    std::size_t searched = 0;
    for (std::int64_t n = 0; n < per * per && searched < kBankProbesSearched; ++n) {
        const auto at = (first + n) % (per * per);
        const int px = cell_x + static_cast<int>(at % per) * static_cast<int>(rule.probe_m);
        const int pz = cell_z + static_cast<int>(at / per) * static_cast<int>(rule.probe_m);
        if (!water.Wet(static_cast<float>(px) + 0.5f, static_cast<float>(pz) + 0.5f))
            continue;
        ++searched;
        // Out from the water: the nearest dry, level place with river water within reach.
        for (int ring = 1; ring <= static_cast<int>(rule.search_m); ++ring) {
            for (int side = 0; side < 8; ++side) {
                static constexpr auto kAround = std::to_array<std::array<int, 2>>(
                    {{0, 1}, {1, 1}, {1, 0}, {1, -1}, {0, -1}, {-1, -1}, {-1, 0}, {-1, 1}});
                const float x =
                    static_cast<float>(px + kAround[static_cast<std::size_t>(side)][0] * ring) +
                    0.5f;
                const float z =
                    static_cast<float>(pz + kAround[static_cast<std::size_t>(side)][1] * ring) +
                    0.5f;
                // Each cell keeps its place inside of itself, so two cells never share a bank.
                if (x < static_cast<float>(cell_x) ||
                    x >= static_cast<float>(cell_x + static_cast<int>(rule.cell_m)) ||
                    z < static_cast<float>(cell_z) ||
                    z >= static_cast<float>(cell_z + static_cast<int>(rule.cell_m)))
                    continue;
                const auto low = LevelGround(world, x, z);
                if (!low || !water.Dry(x, z))
                    continue;
                const auto y_mm = static_cast<std::int32_t>(Millimetres(*low));
                // Facing +Z, +X, -Z, -X: the first of them with the river in reach.
                constexpr std::array<std::array<int, 2>, 4> kFacing{
                    {{0, 1}, {1, 0}, {0, -1}, {-1, 0}}};
                for (std::uint8_t turn = 0; turn < 4; ++turn) {
                    if (water.Wet(x + static_cast<float>(kFacing[turn][0] * reach),
                                  z + static_cast<float>(kFacing[turn][1] * reach))) {
                        found = Spot{{static_cast<std::int32_t>(Millimetres(x)),
                                      y_mm,
                                      static_cast<std::int32_t>(Millimetres(z))},
                                     turn};
                        return BankSearch::Found;
                    }
                }
            }
        }
    }
    return BankSearch::None;
}

constexpr std::array<const char*, 7> kActNames{
    "open", "close", "take", "store", "pack", "unpack", "pack_all"};

// The kind of session action that carries the guard of this act; none for acts that move nothing.
std::optional<SessionActionKind> GuardedKindOf(ContainerAct act) {
    switch (act) {
        case ContainerAct::Take:
            return SessionActionKind::TakeOut;
        case ContainerAct::Store:
            return SessionActionKind::PutIn;
        case ContainerAct::TakeToPack:
            return SessionActionKind::TakeToPack;
        case ContainerAct::PutFromPack:
            return SessionActionKind::PutFromPack;
        case ContainerAct::TakeAll:
            return SessionActionKind::TakeAll;
        case ContainerAct::Open:
        case ContainerAct::Close:
            break;
    }
    return std::nullopt;
}

} // namespace

BankSearch FindRiverBank(const Systems::SHIELD_WorldSystem& world,
                         const luminumbra::game::ContainerBank& rule,
                         std::int32_t cell_x,
                         std::int32_t cell_z,
                         BankPlace& found) {
    Spot spot;
    const auto result = FindBank(world, rule, cell_x, cell_z, spot);
    if (result == BankSearch::Found)
        found = {spot.position_mm, spot.quarter_turns};
    return result;
}

glm::vec3 PlacedContainer::Position() const {
    return glm::vec3(static_cast<float>(position_mm[0]),
                     static_cast<float>(position_mm[1]),
                     static_cast<float>(position_mm[2])) /
           1000.0f;
}

std::string_view ContainerAnswerText(ContainerAnswer answer) {
    switch (answer) {
        case ContainerAnswer::Done:
            return "";
        case ContainerAnswer::NothingThere:
            return "It is no longer there";
        case ContainerAnswer::TooFar:
            return "That is too far away";
        case ContainerAnswer::NotOpen:
            return "It is not open";
        case ContainerAnswer::NoRoom:
            return "There is no room for that";
        case ContainerAnswer::Refused:
            return "That does not go in there";
        case ContainerAnswer::HandsFull:
            return "Your hands are full";
        case ContainerAnswer::NothingHeld:
            return "You hold nothing to put in";
        case ContainerAnswer::PackFull:
            return "Your pack is full";
        case ContainerAnswer::Stale:
            return "That is no longer the one you chose";
        case ContainerAnswer::Unavailable:
            break;
    }
    return "That does not work here";
}

std::uint32_t ContainerItemTag(std::string_view container_id) {
    const auto hash = luminumbra::game::ItemTypeId(container_id);
    return (hash ^ (hash >> 14) ^ (hash >> 28)) & kTagMask;
}

std::uint32_t ContainerSubject(const ContainerRequest& request) {
    return (request.id & 4095u) | (request.slot & 63u) << 12 | (request.item & kTagMask) << 18;
}

ContainerRequest ContainerRequestOf(ContainerAct act, std::uint32_t subject) {
    return {act, subject & 4095u, (subject >> 12) & 63u, subject >> 18};
}

std::string ContainerCommand(const ContainerRequest& request) {
    return "container.use " + std::string(kActNames.at(static_cast<std::size_t>(request.act))) +
           ' ' + std::to_string(request.id) + ' ' + std::to_string(request.slot) + ' ' +
           std::to_string(request.item);
}

bool WorldContainers::Register(GameSession& session, std::string& error) {
    if (const auto* items = session.Items(); items && items->Containers()) {
        m_catalogue = items->Containers();
        m_digest = items->Digest();
    }
    const auto result = session.RegisterModule(kModule, Module());
    if (result != SessionModuleResult::Ok)
        error = "The containers could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

const PlacedContainer* WorldContainers::Find(std::uint32_t id) const {
    const auto found = std::ranges::lower_bound(m_placed, id, {}, &PlacedContainer::id);
    return found == m_placed.end() || found->id != id ? nullptr : &*found;
}

ContainerComponent* WorldContainers::Mutable(const PlacedContainer& placed) const {
    if (!m_session)
        return nullptr;
    auto& registry = m_session->GetRegistry();
    for (const auto entity :
         registry.view<ContainerComponent, const Components::SimulationIdentityComponent>())
        if (registry.get<Components::SimulationIdentityComponent>(entity).id == placed.identity)
            return &registry.get<ContainerComponent>(entity);
    return nullptr;
}

std::unordered_map<std::uint64_t, ContainerComponent*> WorldContainers::States() const {
    std::unordered_map<std::uint64_t, ContainerComponent*> states;
    auto& registry = m_session->GetRegistry();
    for (const auto entity :
         registry.view<ContainerComponent, const Components::SimulationIdentityComponent>())
        states.emplace(registry.get<Components::SimulationIdentityComponent>(entity).id,
                       &registry.get<ContainerComponent>(entity));
    return states;
}

const ContainerComponent* WorldContainers::StateOf(const PlacedContainer& placed) const {
    return Mutable(placed);
}

const luminumbra::game::ContainerBody*
WorldContainers::BodyOf(const PlacedContainer& placed) const {
    const auto* state = m_catalogue ? StateOf(placed) : nullptr;
    if (!state)
        return nullptr;
    const auto found = m_catalogue->bodies.find(state->definition_id);
    return found == m_catalogue->bodies.end() ? nullptr : &found->second;
}

std::vector<WorldContainers::SolidBox> WorldContainers::SolidBoxesNear(const glm::vec3& at,
                                                                       float range) const {
    std::vector<SolidBox> boxes;
    if (!m_catalogue)
        return boxes;
    // A quarter turn swaps the horizontal halves, so the widest half counts either way.
    float widest = 0.0f;
    for (const auto& entry : m_catalogue->bodies)
        for (const auto half : entry.second.half_mm)
            widest = std::max(widest, static_cast<float>(half) / 1000.0f);
    const float reach = range + widest;
    for (const auto& placed : m_placed) {
        const glm::vec3 position = placed.Position();
        if (std::abs(position.x - at.x) > reach || std::abs(position.z - at.z) > reach)
            continue;
        const auto* shape = BodyOf(placed);
        if (!shape)
            continue;
        glm::vec3 half(static_cast<float>(shape->half_mm[0]),
                       static_cast<float>(shape->half_mm[1]),
                       static_cast<float>(shape->half_mm[2]));
        half /= 1000.0f;
        if (placed.quarter_turns % 2)
            std::swap(half.x, half.z);
        const glm::vec3 centre = position + glm::vec3(0.0f, half.y, 0.0f);
        boxes.push_back({centre - half, centre + half});
    }
    return boxes;
}

Containers::OpContext WorldContainers::Context(Containers::ContainerEventStream* events) const {
    return {m_catalogue->tables->items,
            m_catalogue->tables->definitions,
            events,
            m_tick,
            this,
            m_action_tick.value_or(m_tick)};
}

bool WorldContainers::Charges(const std::string& definition_id) const {
    return m_catalogue && m_catalogue->chargers.contains(definition_id);
}

std::optional<Containers::CellState> WorldContainers::At(const std::string& definition_id,
                                                         const std::string& item_id,
                                                         const Containers::CellState& base,
                                                         std::uint64_t anchor,
                                                         std::uint64_t now) const {
    const auto* items = m_session ? m_session->Items() : nullptr;
    if (!items || !m_catalogue)
        return std::nullopt;
    const auto charger = m_catalogue->chargers.find(definition_id);
    if (charger == m_catalogue->chargers.end())
        return std::nullopt;
    const auto* item = items->FindByContainerId(item_id);
    if (!item || !item->cell)
        return std::nullopt;
    return luminumbra::game::ChargeAt(*item->cell,
                                      m_session->GetWorldClock().calendar(),
                                      charger->second.source,
                                      charger->second.rate,
                                      base,
                                      anchor,
                                      now);
}

const PlacedContainer* WorldContainers::Within(const body::BodyKey& key) const {
    const auto walker = m_session && m_catalogue ? WalkerOf(*m_session, key) : std::nullopt;
    if (!walker)
        return nullptr;
    const PlacedContainer* nearest = nullptr;
    double best = kNear;
    for (const auto& placed : m_placed) {
        const double away = LevelDistance(*walker, placed);
        if (away >= best)
            continue;
        const auto* state = StateOf(placed);
        const auto actor = ActorOf(*walker);
        if (!state ||
            (Containers::CheckOpen(Context(nullptr), *state, actor) == Refusal::OutOfReach))
            continue;
        best = away;
        nearest = &placed;
    }
    return nearest;
}

std::vector<Containers::ContextAction>
WorldContainers::Choices(const body::BodyKey& key, const PlacedContainer& placed) const {
    const auto walker = m_session && m_catalogue ? WalkerOf(*m_session, key) : std::nullopt;
    const auto* state = StateOf(placed);
    if (!walker || !state)
        return {};
    const auto* held = m_session->HeldItemOf(key);
    const auto* item = held ? m_session->Items()->FindByType(held->type) : nullptr;
    auto hand = item ? Hand(item->container_id, held->state) : Hand();
    auto actor = ActorOf(*walker);
    actor.inventory = &hand;
    return Containers::ListContextActions(Context(nullptr), *state, actor);
}

ContainerAnswer WorldContainers::Use(const body::BodyKey& key,
                                     const ContainerRequest& request,
                                     const SessionGuard* guard,
                                     std::optional<std::uint64_t> tick) {
    if (!m_session || !m_catalogue)
        return ContainerAnswer::Unavailable;
    // The tick of the request, and nothing after it, however the function is left.
    struct ActionTick {
        std::optional<std::uint64_t>& slot;
        ~ActionTick() {
            slot.reset();
        }
    } const scope{m_action_tick};
    m_action_tick = tick;
    const auto* placed = Find(request.id);
    auto* state = placed ? Mutable(*placed) : nullptr;
    if (!state)
        return ContainerAnswer::NothingThere;
    // The 12-bit number of a container can name another one by the time a request arrives.
    if (guard && guard->container != placed->identity)
        return ContainerAnswer::Stale;
    if (!ChosenItemsAreThere(key, request, *state, guard))
        return ContainerAnswer::Stale;
    const auto walker = WalkerOf(*m_session, key);
    if (!walker || m_session->BodyIsDown(key))
        return ContainerAnswer::Unavailable;
    SupplyFrame(*placed, *state);
    const auto actor = ActorOf(*walker);
    const bool open =
        state->lid == Containers::LidState::Open || state->lid == Containers::LidState::Opening;
    switch (request.act) {
        case ContainerAct::Open:
            if (open &&
                Containers::CheckOpen(Context(nullptr), *state, actor) != Refusal::OutOfReach)
                return ContainerAnswer::Done;
            return AnswerOf(
                Containers::Open(Context(&m_events), placed->identity, *state, actor).refusal);
        case ContainerAct::Close: {
            // Whoever still reaches into it keeps it open.
            const auto walkers = Walkers(*m_session);
            const bool shared = std::ranges::any_of(walkers, [&](const Walker& other) {
                return body::CompareKeys(other.key, key) != 0 &&
                       Containers::CheckClose(Context(nullptr), *state, ActorOf(other)) !=
                           Refusal::OutOfReach;
            });
            if (!open || shared || m_reserved.contains(placed->identity))
                return ContainerAnswer::Done;
            return AnswerOf(
                Containers::Close(Context(&m_events), placed->identity, *state, actor).refusal);
        }
        case ContainerAct::Take:
            return Take(key, *placed, *state, actor, request);
        case ContainerAct::Store:
            return Store(key, *placed, *state, actor);
        case ContainerAct::TakeToPack:
        case ContainerAct::PutFromPack:
        case ContainerAct::TakeAll:
            return MoveWithPack(key, *placed, *state, actor, request);
    }
    return ContainerAnswer::Unavailable;
}

// An item that is more than its kind (a cell, a socketed tool) is chosen by its serial. The stack
// that the request names must hold exactly the one that the guard names; a request without a
// guard may only move items that are their kind alone. Slots that hold nothing are left to the
// ordinary answers.
bool WorldContainers::ChosenItemsAreThere(const body::BodyKey& key,
                                          const ContainerRequest& request,
                                          const ContainerComponent& state,
                                          const SessionGuard* guard) const {
    const auto named = [&](const Containers::ItemStack& stack) {
        return stack.empty() || GuardNames(guard, stack.state.Identity());
    };
    switch (request.act) {
        case ContainerAct::Take:
        case ContainerAct::TakeToPack:
            return request.slot >= state.store.slots.size() ||
                   named(state.store.slots[request.slot]);
        case ContainerAct::PutFromPack: {
            const auto* packs = m_session->Packs();
            const auto pack = packs ? packs->Of(key.id) : Containers::ItemStore{};
            return request.slot >= pack.slots.size() || named(pack.slots[request.slot]);
        }
        case ContainerAct::Store: {
            const auto* held = m_session->HeldItemOf(key);
            return !held || ((!guard || guard->held == held->id) &&
                             GuardNames(guard, held->state.Identity()));
        }
        case ContainerAct::TakeAll:
            // Without a guard (an old client, or a hand made input) the whole state of every
            // item still moves with it, so nothing is lost or copied; only the promise "this
            // serial, this container revision" is not asked of such an act.
            return !guard || guard->container_revision == state.revision;
        case ContainerAct::Open:
        case ContainerAct::Close:
            break;
    }
    return true;
}

ContainerAnswer WorldContainers::Take(const body::BodyKey& key,
                                      const PlacedContainer& placed,
                                      ContainerComponent& state,
                                      Containers::Actor actor,
                                      const ContainerRequest& request) {
    // An earlier hand still settles its deposit here; the stacks may change under this one.
    if (m_reserved.contains(placed.identity))
        return ContainerAnswer::Unavailable;
    const auto* props = m_session->Props();
    if (m_session->HeldItemOf(key) || (props && props->HeldBy(key.id)))
        return ContainerAnswer::HandsFull;
    auto hand = Hand();
    actor.inventory = &hand;
    if (const auto refusal = Containers::CheckTake(Context(nullptr), state, actor, request.slot, 1);
        refusal != Refusal::None)
        return AnswerOf(refusal);
    const auto& stack = state.store.slots.at(request.slot);
    const auto* item = m_session->Items()->FindByContainerId(stack.item_id);
    if (!item || ContainerItemTag(item->container_id) != request.item)
        return ContainerAnswer::NothingThere;
    auto after = state;
    Containers::ContainerEventStream events;
    const auto take =
        Containers::Take(Context(&events), placed.identity, after, actor, request.slot, 1);
    if (!take.ok()) {
        return AnswerOf(take.refusal);
    }
    // What the hand got: a cell out of a charger has the charge of this tick.
    const auto taken = hand.slots.front().state;
    // Publish the staged withdrawal only after the ground accepts the item.
    const auto object = m_session->SpawnGroundObject(
        item->type, actor.x_mm, actor.y_mm, actor.z_mm, item->despawn_after, item->payload, taken);
    if (object == 0)
        return ContainerAnswer::Unavailable;
    state = std::move(after);
    for (auto& event : events.Drain()) {
        m_events.Push(std::move(event));
    }
    // A hand that something else fills in this step leaves it at the feet.
    static_cast<void>(m_session->GiveGroundItem(key, object));
    return ContainerAnswer::Done;
}

bool WorldContainers::Reserves(const body::BodyKey& owner) const {
    return std::ranges::any_of(m_reserved, [&](const auto& entry) {
        return std::ranges::any_of(entry.second,
                                   [&](const auto& request) { return request.owner == owner; });
    });
}

void WorldContainers::CancelReservation(const body::BodyKey& owner) {
    for (auto& [id, requests] : m_reserved) {
        std::erase_if(requests, [&](const auto& request) { return request.owner == owner; });
    }
    std::erase_if(m_reserved, [](const auto& entry) { return entry.second.empty(); });
}

// Replay promises over the current chest without exposing any of them as a source.
bool WorldContainers::Reserve(std::uint64_t identity, Containers::ItemStore& store) const {
    const auto found = m_reserved.find(identity);
    if (found == m_reserved.end()) {
        return true;
    }
    return std::ranges::all_of(found->second, [&](const auto& request) {
        const auto& item = request.item;
        return Containers::Insert(Context(nullptr), store, item.item_id, item.count, item.state) ==
               Refusal::None;
    });
}

std::optional<bool> WorldContainers::PackDepositResult(const body::BodyKey& owner) const {
    for (const auto& [identity, requests] : m_reserved) {
        for (const auto& request : requests) {
            if (request.pack && request.owner == owner) {
                return request.pack->committed;
            }
        }
    }
    return std::nullopt;
}

bool WorldContainers::Deposit(std::uint64_t identity, const Reservation& request) {
    if (!request.pack) {
        return false;
    }
    const auto& deposit = *request.pack;
    const auto* placed = Find(deposit.id);
    auto* state = placed && placed->identity == identity ? Mutable(*placed) : nullptr;
    auto* packs = m_session->Packs();
    if (!state || !packs) {
        return false;
    }
    auto pack = packs->Of(request.owner.id);
    const auto& source = pack.slots.at(deposit.slot);
    if (source.item_id != request.item.item_id || source.state != request.item.state ||
        source.count < request.item.count) {
        return false;
    }
    auto actor = deposit.actor;
    actor.inventory = &pack;
    auto after = *state;
    Containers::ContainerEventStream events;
    const auto move =
        Containers::Put(Context(&events), identity, after, actor, deposit.slot, request.item.count);
    if (!move.ok() || !packs->Set(request.owner.id, pack)) {
        return false;
    }
    *state = std::move(after);
    for (auto& event : events.Drain()) {
        event.verb = Containers::Verb::Transfer;
        m_events.Push(std::move(event));
    }
    return true;
}

void WorldContainers::CommitPacksAfter(const body::BodyKey& owner) {
    for (auto& [identity, requests] : m_reserved) {
        bool follows = false;
        for (auto& request : requests) {
            if (!request.pack) {
                follows = request.owner == owner;
            } else if (follows) {
                request.pack->committed = Deposit(identity, request);
            }
        }
    }
}

ContainerAnswer WorldContainers::Store(const body::BodyKey& key,
                                       const PlacedContainer& placed,
                                       ContainerComponent& state,
                                       Containers::Actor actor) {
    const auto* held = m_session->HeldItemOf(key);
    if (!held)
        return ContainerAnswer::NothingHeld;
    const auto* item = m_session->Items()->FindByType(held->type);
    // Stacks preserve condition and batch date but cannot hold arbitrary payloads.
    if (!item || held->payload != item->payload || item->payload != 0)
        return ContainerAnswer::Refused;
    auto hand = Hand(item->container_id, held->state);
    actor.inventory = &hand;
    // Later commands in this batch must see the space already promised to other hands.
    auto reserved = state;
    if (!Reserve(placed.identity, reserved.store)) {
        return ContainerAnswer::NoRoom;
    }
    const auto move = Containers::Put(Context(nullptr), placed.identity, reserved, actor, 0, 1);
    if (!move.ok()) {
        return AnswerOf(move.refusal);
    }
    actor.inventory = nullptr;
    const auto put =
        [this, id = placed.id, identity = placed.identity, name = item->container_id, actor](
            const GroundObject& spent) mutable {
            auto rest = Hand(name, spent.state);
            actor.inventory = &rest;
            const auto* place = Find(id);
            auto* now = place && place->identity == identity ? Mutable(*place) : nullptr;
            return now && Containers::Put(Context(&m_events), identity, *now, actor, 0, 1).ok();
        };
    if (!m_session->TransferHeldItem(key, put)) {
        return ContainerAnswer::Unavailable;
    }
    m_reserved[placed.identity].push_back({key, {item->container_id, 1, held->state}});
    return ContainerAnswer::Done;
}

ContainerAnswer WorldContainers::MoveWithPack(const body::BodyKey& key,
                                              const PlacedContainer& placed,
                                              ContainerComponent& state,
                                              Containers::Actor actor,
                                              const ContainerRequest& request) {
    auto* const packs = m_session->Packs();
    if (!packs || PackDepositResult(key).has_value()) {
        return ContainerAnswer::Unavailable;
    }
    auto pack = packs->Of(key.id);
    actor.inventory = &pack;
    const auto before = state;
    const bool puts = request.act == ContainerAct::PutFromPack;
    if (!puts && m_reserved.contains(placed.identity)) {
        return ContainerAnswer::Unavailable;
    }
    const auto& from = puts ? pack.slots : state.store.slots;
    auto available = state;
    if (puts && !Reserve(placed.identity, available.store)) {
        return ContainerAnswer::NoRoom;
    }
    const auto& into = puts ? available.store : pack;
    // One sound for a whole armful.
    Containers::ContainerEventStream moves;
    const auto quiet = Context(nullptr), loud = Context(&moves);
    const auto move = [&](std::uint32_t slot) {
        const auto count = Containers::RoomFor(
            quiet, into, from[slot].item_id, from[slot].count, from[slot].state);
        // Without room this asks for one, to learn the reason.
        const auto wanted = (std::max)(count, 1u);
        const auto refusal = puts ? Containers::CheckPut(quiet, available, actor, slot, wanted)
                                  : Containers::CheckTake(quiet, state, actor, slot, wanted);
        if (refusal != Refusal::None) {
            return refusal;
        }
        if (puts && m_reserved.contains(placed.identity)) {
            // The earlier hand may fill a stack. Keep the batch in its pack until
            // that hand has settled so the same stack gets the same date.
            auto item = from.at(slot);
            item.count = wanted;
            actor.inventory = nullptr;
            m_reserved.at(placed.identity)
                .push_back({key, std::move(item), PackDeposit{placed.id, slot, actor}});
            return Refusal::None;
        }
        return (puts ? Containers::Put(loud, placed.identity, state, actor, slot, wanted)
                     : Containers::Take(loud, placed.identity, state, actor, slot, wanted))
            .refusal;
    };
    auto refusal = Refusal::SlotEmpty;
    if (request.act == ContainerAct::TakeAll) {
        for (std::uint32_t slot = 0; slot < from.size(); ++slot)
            if (!from[slot].empty())
                refusal = move(slot);
    } else if (request.slot < from.size() && !from[request.slot].empty() &&
               ContainerItemTag(from[request.slot].item_id) == request.item) {
        refusal = move(request.slot);
    }
    auto moved = moves.Drain();
    if (moved.empty()) {
        const auto answer = AnswerOf(refusal);
        return answer == ContainerAnswer::NoRoom && !puts ? ContainerAnswer::PackFull : answer;
    }
    if (!packs->Set(key.id, pack)) {
        state = before; // too many packs in this world
        return ContainerAnswer::Unavailable;
    }
    moved.front().verb = Containers::Verb::Transfer;
    m_events.Push(std::move(moved.front()));
    return ContainerAnswer::Done;
}

std::uint32_t WorldContainers::Place(std::string_view definition,
                                     const std::array<std::int32_t, 3>& position_mm,
                                     std::uint8_t quarter_turns,
                                     std::optional<std::array<std::int32_t, 2>> site) {
    const auto* kind = m_catalogue ? m_catalogue->tables->definitions.Find(definition) : nullptr;
    if (!m_session || !kind || quarter_turns > 3 || m_placed.size() >= kMaxContainers ||
        std::ranges::any_of(position_mm, [](std::int32_t axis) {
            return axis < -kMaxCoordinateMm || axis > kMaxCoordinateMm;
        }))
        return 0;
    auto& registry = m_session->GetRegistry();
    const auto* source = registry.ctx().find<simulation::PlantIdentitySource>();
    const auto identity =
        source ? simulation::AllocateSimulationIdentity(*source->ledger) : std::nullopt;
    if (!identity)
        return 0;
    PlacedContainer placed;
    placed.identity = identity->id;
    placed.position_mm = position_mm;
    placed.quarter_turns = quarter_turns;
    placed.site = site.value_or(std::array{position_mm[0], position_mm[2]});
    auto at = m_placed.begin();
    for (placed.id = 1; at != m_placed.end() && at->id == placed.id; ++at)
        ++placed.id;
    auto state = Containers::MakeContainer(*kind);
    SupplyFrame(placed, state);
    const auto entity = registry.create();
    registry.emplace<Components::SimulationIdentityComponent>(entity, *identity);
    registry.emplace<ContainerComponent>(entity, std::move(state));
    m_placed.insert(at, placed);
    return placed.id;
}

std::uint32_t WorldContainers::LeavePack(const Containers::ItemStore& pack,
                                         const std::array<std::int64_t, 3>& feet_mm) {
    const auto* kind = m_catalogue ? m_catalogue->tables->definitions.Find(kLeftPack) : nullptr;
    if (!m_session || !kind || kind->slots != pack.slots.size() ||
        std::ranges::any_of(feet_mm,
                            [](std::int64_t axis) {
                                return axis < -kMaxCoordinateMm || axis > kMaxCoordinateMm;
                            }) ||
        Containers::StoreMassG(pack, m_catalogue->tables->items) > kind->max_mass_g ||
        Containers::StoreVolumeMl(pack, m_catalogue->tables->items) > kind->max_volume_ml)
        return 0;
    // Feet may rest a little inside of the ground, so the search starts above them.
    const auto ground = m_session->GroundBelowMm({feet_mm[0], feet_mm[1] + kStepMm, feet_mm[2]});
    const auto id = Place(kLeftPack,
                          {static_cast<std::int32_t>(feet_mm[0]),
                           static_cast<std::int32_t>(ground.value_or(feet_mm[1])),
                           static_cast<std::int32_t>(feet_mm[2])},
                          0);
    if (id != 0)
        Mutable(*Find(id))->store.slots = pack.slots;
    return id;
}

void WorldContainers::RemoveEmptyPacks() {
    auto& registry = m_session->GetRegistry();
    std::vector<entt::entity> empty;
    for (const auto entity :
         registry.view<ContainerComponent, const Components::SimulationIdentityComponent>()) {
        const auto& state = registry.get<ContainerComponent>(entity);
        if (state.definition_id == kLeftPack && state.lid == Containers::LidState::Closed &&
            std::ranges::all_of(state.store.slots, &Containers::ItemStack::empty))
            empty.push_back(entity);
    }
    for (const auto entity : empty) {
        const auto identity = registry.get<Components::SimulationIdentityComponent>(entity).id;
        std::erase_if(m_placed,
                      [identity](const auto& placed) { return placed.identity == identity; });
        registry.destroy(entity);
    }
}

void WorldContainers::SupplyFrame(const PlacedContainer& placed, ContainerComponent& state) const {
    const auto body = m_catalogue->bodies.find(state.definition_id);
    state.access_x_mm = placed.position_mm[0];
    state.access_y_mm =
        placed.position_mm[1] + (body == m_catalogue->bodies.end() ? 0 : body->second.half_mm[1]);
    state.access_z_mm = placed.position_mm[2];
}

void WorldContainers::Step(std::uint64_t tick) {
    m_tick = tick;
    if (!m_catalogue)
        return;
    // A loaded world knows the containers but not where they stand.
    const auto states = States();
    std::erase_if(m_placed, [&](const PlacedContainer& placed) {
        const auto found = states.find(placed.identity);
        if (found == states.end())
            return true;
        SupplyFrame(placed, *found->second);
        return false;
    });
    const auto walkers = Walkers(*m_session);
    for (const auto& placed : m_placed) {
        auto* const state = states.at(placed.identity);
        if (state->lid != Containers::LidState::Open || m_reserved.contains(placed.identity))
            continue;
        const bool used = std::ranges::any_of(walkers, [&](const Walker& walker) {
            return Containers::CheckClose(Context(nullptr), *state, ActorOf(walker)) !=
                   Refusal::OutOfReach;
        });
        const Containers::Actor nobody{state->access_x_mm, state->access_y_mm, state->access_z_mm};
        if (!used)
            static_cast<void>(
                Containers::Close(Context(&m_events), placed.identity, *state, nobody));
    }
    Containers::TickContainers(m_session->GetRegistry(), Context(&m_events));
    const auto previous = m_placed.size();
    RemoveEmptyPacks();
    const auto remaining = m_placed.size();
    if (auto* packs = m_session->Packs()) {
        packs->RetryPlacement();
    }
    if (tick % kPlacingTicks == 0) {
        PlaceNearPlayers();
    }
    // Entity erasure can move component storage. Rebuild only after structural changes.
    if (remaining != previous || remaining != m_placed.size()) {
        PublishSolids(States());
    } else {
        PublishSolids(states);
    }
}

bool WorldContainers::StandsAt(const SiteKey& key) const {
    return std::ranges::any_of(m_placed, [&](const PlacedContainer& placed) {
        const auto* state = StateOf(placed);
        return placed.site == key.second && state && state->definition_id == key.first;
    });
}

std::optional<std::vector<Containers::ItemStack>> WorldContainers::StageLoot(
    const luminumbra::game::ContainerPlace& rule, std::uint64_t site_seed, int seed) {
    auto rng = luminumbra::core::DeterministicRng::for_module(
        static_cast<std::uint64_t>(seed), "luminumbra", "container_loot", site_seed, 0);
    const auto* source = m_session->GetRegistry().ctx().find<simulation::PlantIdentitySource>();
    // The state of one recovered row for a given serial; empty when no item takes it.
    const auto recovered_state = [&](const luminumbra::game::ItemDefinition& item,
                                     const luminumbra::game::ContainerLoot& loot,
                                     std::uint64_t serial) -> std::optional<Containers::ItemState> {
        Containers::ItemState state;
        if (item.cell) {
            state.cell = {.serial = serial,
                          .charge = static_cast<std::uint16_t>(loot.charge),
                          .damaged = static_cast<std::uint8_t>(loot.damaged ? 1 : 0)};
        } else {
            state.tool_serial = serial;
            state.condition = static_cast<std::uint8_t>(loot.condition);
            state.made_tick = 0;
        }
        if (!item.Accepts(state, 0))
            return std::nullopt;
        return state;
    };
    // First every draw, in order, with nothing spent: whatever the world cannot give leaves it as
    // it was. A refused site must not use up serials, for it is asked again by the next pass unless
    // it is marked, and a failed attempt in the middle would have spent the serials before it.
    struct Row {
        const luminumbra::game::ItemDefinition* item = nullptr;
        const luminumbra::game::ContainerLoot* loot = nullptr;
        std::uint32_t count = 0;
        bool individual = false;
    };
    std::vector<Row> rows;
    std::uint64_t serials = 0;
    for (const auto& loot : rule.loot) {
        // Every entry draws, whatever becomes of it, so a later entry never shifts an earlier one.
        const auto count =
            loot.min + static_cast<std::uint32_t>(rng.next_u64() % (loot.max - loot.min + 1u));
        const auto* item = m_session->Items()->FindByContainerId(loot.item);
        const auto* traits = m_catalogue->tables->items.Find(loot.item);
        Row row{item, &loot, count, false};
        if (count == 0 || !item || !traits)
            row.item = nullptr;
        else if (loot.recovered) {
            // Any serial shows whether the item takes this state at all.
            if (!recovered_state(*item, loot, 1))
                return std::nullopt;
            row.individual = true;
            ++serials;
        }
        rows.push_back(row);
    }
    // The serials of the items, and the identity of the container that holds them.
    if (serials != 0 && (!source || source->ledger->next_persistent_id() >
                                        ActiveRegionLedger::kPersistentIdLimit - (serials + 1)))
        return std::nullopt;

    std::vector<Containers::ItemStack> staged;
    for (const auto& row : rows) {
        if (!row.item) {
            staged.emplace_back();
        } else if (!row.individual) {
            // A fresh state is never an individual item: only the recovered rows make one.
            const auto* traits = m_catalogue->tables->items.Find(row.loot->item);
            staged.push_back(
                row.item->NewState(m_tick).Fits(traits->state_kind)
                    ? Containers::ItemStack{row.loot->item, row.count, row.item->NewState(m_tick)}
                    : Containers::ItemStack{});
        } else {
            const auto identity = simulation::AllocateSimulationIdentity(*source->ledger);
            const auto state =
                identity ? recovered_state(*row.item, *row.loot, identity->id) : std::nullopt;
            if (!state)
                return std::nullopt;
            staged.push_back({row.loot->item, 1, *state});
        }
    }
    return staged;
}

void WorldContainers::PlaceNearPlayers() {
    const auto world = m_session->WatchWorldSystem().lock();
    if (!world || !world->structures_enabled())
        return;
    if (m_unfitSeed != world->get_seed()) {
        m_unfit.clear();
        m_banks.clear();
        m_bankLookups.Clear();
    }
    m_unfitSeed = world->get_seed();
    const auto walkers = Walkers(*m_session);
    // Puts a container down and stocks it in one step: the stacks (and the serials of whatever
    // is individual in them) exist before the container does, so a refusal leaves nothing behind.
    // False when no more containers can be placed at all. A place that cannot take its container is
    // left alone from then on: its serials are spent, so asking again would spend more each pass.
    const auto publish = [&](const luminumbra::game::ContainerPlace* rule,
                             const SiteKey& kind,
                             std::string_view container,
                             const Spot& spot,
                             const std::array<std::int32_t, 2>& key,
                             std::uint64_t site_seed) {
        if (m_placed.size() >= kMaxContainers)
            return false;
        std::optional<std::vector<Containers::ItemStack>> staged{
            std::vector<Containers::ItemStack>{}};
        if (rule)
            staged = StageLoot(*rule, site_seed, world->get_seed());
        if (!staged) {
            // This site cannot be stocked (the world has no identities left for it, or its rule
            // names a state that no item takes). Nothing was spent, and it is left alone from
            // then on; the places after it still get their turn.
            m_unfit.insert(kind);
            return m_placed.size() < kMaxContainers;
        }
        const auto id = Place(container, spot.position_mm, spot.quarter_turns, key);
        auto* state = id == 0 ? nullptr : Mutable(*Find(id));
        if (!state) {
            m_unfit.insert(kind);
            return m_placed.size() < kMaxContainers;
        }
        std::size_t slot = 0;
        for (auto& stack : *staged)
            if (!stack.empty())
                state->store.slots.at(slot++) = std::move(stack);
        return true;
    };
    for (std::size_t row = 0; row < m_catalogue->places.size(); ++row) {
        const auto& rule = m_catalogue->places[row];
        const auto pool = std::ranges::find(
            world->structure_pools(), rule.pool, &World::StructureTemplatePool::type);
        if (pool == world->structure_pools().end() || !pool->ok())
            continue;
        for (const auto& walker : walkers) {
            const auto x = static_cast<int>(walker.feet_mm[0] / 1000);
            const auto z = static_cast<int>(walker.feet_mm[2] / 1000);
            constexpr int kLimit = World::kMaxStructureCoordinate - 4096;
            if (std::abs(x) > kLimit || std::abs(z) > kLimit)
                continue;
            // Cells are chosen by their centres, so one spacing of padding reaches every site.
            const int pad = kPlacingRange + pool->spacing;
            for (auto site :
                 World::SitesInArea(*pool, world->get_seed(), x - pad, z - pad, x + pad, z + pad)) {
                const std::array<std::int32_t, 2> key{site.origin.x, site.origin.z};
                const SiteKey kind{rule.container, key};
                if (std::abs(key[0] - x) > kPlacingRange || std::abs(key[1] - z) > kPlacingRange ||
                    m_unfit.contains(kind) || StandsAt(kind))
                    continue;
                const float ground = world->GetTerrainHeightAt(static_cast<float>(key[0]),
                                                               static_cast<float>(key[1]));
                site.origin.y = static_cast<int>(std::floor(ground));
                // The spots of the rows before this one in the same pool, wherever those
                // containers are now: a row never takes the place of an earlier row.
                std::optional<Spot> spot;
                if (ground >= SEA_LEVEL) {
                    std::vector<Spot> apart;
                    for (std::size_t earlier = 0; earlier <= row; ++earlier) {
                        if (m_catalogue->places[earlier].pool != rule.pool)
                            continue;
                        spot = SpotBeside(*world, *pool, site, apart);
                        if (earlier != row && spot)
                            apart.push_back(*spot);
                    }
                }
                if (!spot) {
                    m_unfit.insert(kind);
                    continue;
                }
                PlacedContainer there;
                there.position_mm = spot->position_mm;
                if (std::ranges::any_of(walkers, [&](const Walker& other) {
                        return LevelDistance(other, there) < kClearOfBodies;
                    }))
                    continue;
                if (!publish(&rule, kind, rule.container, *spot, key, site.site_seed))
                    return;
            }
        }
    }
    // Waterside containers: the cells that reach around any player, once each and in order.
    std::set<SiteKey> cells;
    for (const auto& bank : m_catalogue->banks) {
        const std::int64_t size = bank.cell_m;
        const auto first = [&](std::int64_t metres) {
            const auto low = metres - kPlacingRange;
            return (low >= 0 ? low : low - (size - 1)) / size;
        };
        for (const auto& walker : walkers) {
            const std::int64_t x = walker.feet_mm[0] / 1000, z = walker.feet_mm[2] / 1000;
            constexpr std::int64_t kLimit = World::kMaxStructureCoordinate - 4096;
            if (std::abs(x) > kLimit || std::abs(z) > kLimit)
                continue;
            const auto last = [&](std::int64_t metres) {
                return first(metres + 2 * kPlacingRange);
            };
            for (auto cx = first(x); cx <= last(x); ++cx)
                for (auto cz = first(z); cz <= last(z); ++cz)
                    cells.insert({bank.container,
                                  {static_cast<std::int32_t>(cx * size),
                                   static_cast<std::int32_t>(cz * size)}});
        }
    }
    m_bankLookups.BeginPass();
    for (const auto& kind : cells) {
        if (m_unfit.contains(kind) || StandsAt(kind))
            continue;
        const auto rule = std::ranges::find(
            m_catalogue->banks, kind.first, &luminumbra::game::ContainerBank::container);
        if (rule == m_catalogue->banks.end())
            continue;
        auto found = m_banks.find(kind);
        if (found == m_banks.end()) {
            if (!m_bankLookups.May())
                continue;
            Spot spot;
            const auto result = FindBank(*world, *rule, kind.second[0], kind.second[1], spot);
            m_bankLookups.Decided();
            found =
                m_banks
                    .emplace(kind,
                             FoundBank{
                                 result == BankSearch::Found, spot.position_mm, spot.quarter_turns})
                    .first;
        }
        if (!found->second.found)
            continue;
        PlacedContainer there;
        there.position_mm = found->second.position_mm;
        // Only a place that a player is near is put down; a body is never inside of it.
        if (std::ranges::none_of(walkers,
                                 [&](const Walker& other) {
                                     return LevelDistance(other, there) <= kPlacingRange;
                                 }) ||
            std::ranges::any_of(walkers, [&](const Walker& other) {
                return LevelDistance(other, there) < kClearOfBodies;
            }))
            continue;
        if (!publish(nullptr,
                     kind,
                     kind.first,
                     Spot{found->second.position_mm, found->second.quarter_turns},
                     kind.second,
                     0))
            return;
    }
}

void WorldContainers::PublishSolids(
    const std::unordered_map<std::uint64_t, ContainerComponent*>& states) {
    auto* physics = m_session->GetPhysicsSystem();
    if (!physics)
        return;
    for (const auto& key : m_solids)
        physics->remove_collision_solid(key);
    m_solids.clear();
    const auto walkers = Walkers(*m_session);
    for (const auto& placed : m_placed) {
        if (std::ranges::none_of(walkers, [&](const Walker& walker) {
                return LevelDistance(walker, placed) <= kPlacingRange;
            }))
            continue;
        const auto* state = states.at(placed.identity);
        const auto found = m_catalogue->bodies.find(state->definition_id);
        // A left pack appears where somebody may stand, so it stops nobody.
        if (found == m_catalogue->bodies.end() || state->definition_id == kLeftPack) {
            continue;
        }
        const auto* shape = &found->second;
        glm::vec3 half(static_cast<float>(shape->half_mm[0]),
                       static_cast<float>(shape->half_mm[1]),
                       static_cast<float>(shape->half_mm[2]));
        half /= 1000.0f;
        if (placed.quarter_turns % 2 == 1)
            std::swap(half.x, half.z);
        body::SolidDescriptor solid;
        solid.key = {body::kContainerProvider, 0, placed.id};
        solid.center = placed.Position() + glm::vec3(0.0f, half.y, 0.0f);
        solid.half_extents = half;
        if (physics->register_collision_solid(solid))
            m_solids.push_back(solid.key);
    }
}

ComponentCodec WorldContainers::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes = kMaxContainers * (kRecordBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        for (const auto& placed : static_cast<const WorldContainers*>(state)->m_placed)
            out.push_back({placed.id, Encode(placed)});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        std::set<std::uint64_t> identities;
        for (const auto& record : records) {
            PlacedContainer placed;
            if (const char* refusal = Decode(record, placed)) {
                reason = refusal;
                return false;
            }
            if (!identities.insert(placed.identity).second) {
                reason = "two places for one container";
                return false;
            }
        }
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<WorldContainers*>(state);
            own.ClearReservations();
            own.m_placed.clear();
            own.m_unfit.clear();
            own.m_banks.clear();
            own.m_bankLookups.Clear();
            static_cast<void>(own.m_events.Drain());
            for (const auto& record : records) {
                PlacedContainer placed;
                if (Decode(record, placed) == nullptr)
                    own.m_placed.push_back(placed);
            }
            std::ranges::sort(own.m_placed, {}, &PlacedContainer::id);
        };
    return codec;
}

SessionModule WorldContainers::Module() {
    SessionModule module;
    module.state = this;
    module.reports_plant_edits = true;
    module.components = {Codec()};
    module.content_digest = m_digest;
    module.start = [](void* state, GameSession& session, ModuleRegistry&) noexcept {
        static_cast<WorldContainers*>(state)->m_session = &session;
        return true;
    };
    module.stop = [](void* state, GameSession& session) noexcept {
        auto& own = *static_cast<WorldContainers*>(state);
        if (auto* physics = session.GetPhysicsSystem())
            for (const auto& key : own.m_solids)
                physics->remove_collision_solid(key);
        own.m_solids.clear();
        own.m_session = nullptr;
    };
    // After the actions of the players, before the bodies move.
    module.tasks = {{.id = "containers.step",
                     .phase = "Admission",
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         static_cast<WorldContainers*>(state)->Step(context.tick);
                     }}};
    // The components hold all state, and a checkpoint already carries them.
    module.checkpoint = SessionModuleState{.version = 1,
                                           .max_bytes = 1,
                                           .state = this,
                                           .capture =
                                               [](const void*, std::string& bytes) {
                                                   bytes.clear();
                                                   return true;
                                               },
                                           .restore =
                                               [](void*, std::string_view bytes) {
                                                   return bytes.empty();
                                               }};
    // For a player alone in a world. Players of a shared world act through SessionActions,
    // which knows who asks.
    Commands::Definition use;
    use.name = "container.use";
    use.description =
        "Open or close a container, or move items between it and the hand or the pack";
    const auto number = [](const char* name, float maximum) {
        return Commands::Argument{.name = name,
                                  .type = Commands::ArgumentType::Float,
                                  .minimum = 0.0f,
                                  .maximum = maximum};
    };
    use.arguments = {{.name = "act",
                      .type = Commands::ArgumentType::Enum,
                      .choices = {kActNames.begin(), kActNames.end()}},
                     number("id", static_cast<float>(kMaxContainers)),
                     number("slot", 63.0f),
                     number("item", static_cast<float>(kTagMask))};
    // What the player saw, as canonical decimal text (see ParseSessionIdentity): the held object,
    // the serial of the item chosen, the container and its revision. A serialized item is only
    // moved with them.
    for (const char* name : {"held", "serial", "container", "revision"}) {
        use.arguments.push_back(
            {.name = name, .type = Commands::ArgumentType::String, .optional = true});
    }
    use.authority = Commands::Authority::Authoritative;
    use.state = this;
    use.execute = [](void* state, const Commands::Invocation& call) -> Commands::Result {
        auto& own = *static_cast<WorldContainers*>(state);
        const auto walkers = own.m_session ? Walkers(*own.m_session) : std::vector<Walker>{};
        if (walkers.size() != 1)
            return {Commands::Status::Unavailable, "This works only for a player alone in a world"};
        const auto text = [&](std::size_t i) {
            return call.arguments.size() > i
                       ? std::string_view(std::get<std::string>(call.arguments[i]))
                       : std::string_view{};
        };
        SessionGuard guard;
        const bool guarded = call.arguments.size() > 4;
        SessionGuardText said;
        said.held = text(4);
        said.place_serial = text(5);
        said.container = text(6);
        said.container_revision = text(7);
        if (guarded && !ParseSessionGuard(said, 0, guard)) {
            return {Commands::Status::InvalidInput, "Not an identity"};
        }
        const auto whole = [&](std::size_t i) {
            return static_cast<std::uint32_t>(std::get<float>(call.arguments[i]));
        };
        const auto act = std::ranges::find(kActNames, std::get<std::string>(call.arguments[0]));
        const auto kind =
            GuardedKindOf(static_cast<ContainerAct>(std::distance(kActNames.begin(), act)));
        if (guarded && (!kind || !CanonicalSessionGuard(*kind, guard)))
            return {Commands::Status::InvalidInput, "Not an identity of that"};
        const auto answer =
            own.Use(walkers.front().key,
                    {static_cast<ContainerAct>(std::distance(kActNames.begin(), act)),
                     whole(1),
                     whole(2),
                     whole(3)},
                    guarded ? &guard : nullptr,
                    call.tick);
        if (answer != ContainerAnswer::Done)
            return {Commands::Status::Failed, std::string(ContainerAnswerText(answer))};
        return {Commands::Status::Ok, "Container " + std::to_string(whole(1))};
    };
    module.commands = {use};
    return module;
}

} // namespace Luminumbra::world
