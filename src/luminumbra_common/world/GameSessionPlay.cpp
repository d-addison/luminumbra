#include "../components/CoreComponents.h"
#include "../components/CreatureComponents.h"
#include "../core/IntegerPrimitives.h"
#include "../core/Log.h"
#include "../core/StrictJson.h"
#include "../game/ItemCatalogue.h"
#include "../game/ItemContainers.h"
#include "../game/SessionWorld.h"
#include "../game/ThrownItems.h"
#include "../persistence/SavedInputFile.h"
#include "../props/PropCodec.h"
#include "BodyHealth.h"
#include "BodyNeeds.h"
#include "BodyPacks.h"
#include "GameSession.h"
#include "HearthSites.h"
#include "Hearths.h"
#include "HunterAttacks.h"
#include "LivingDanger.h"
#include "LooseProps.h"
#include "Residents.h"
#include "SessionAction.h"
#include "TerrainSpawn.h"
#include "WorldContainers.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace Luminumbra::world {

bool GameSession::ValidItemAt(const GroundObject& object,
                              const luminumbra::game::ItemCatalogue* items,
                              std::uint64_t tick) {
    if (!GroundObjectStore::valid(object) || object.spawn_tick > tick)
        return false;
    if (!items)
        return !object.state.Serialized();
    const auto* item = items->FindByType(object.type);
    return item && item->Accepts(object.state, object.despawn_after);
}

bool GameSession::AdmitItemRecords(std::span<const ComponentBlock> blocks,
                                   std::span<const body::HeldContinuation> custody,
                                   const GroundObjectStore& ground,
                                   std::span<const Containers::ContainerRecord> containers,
                                   const luminumbra::game::ItemCatalogue* items,
                                   std::uint64_t tick,
                                   std::uint64_t next_id,
                                   std::set<std::uint64_t>& identities,
                                   std::string& error,
                                   const SessionPlayers* players) {
    for (const auto& [id, object] : ground.objects()) {
        if (items && !items->FindByType(object.type)) {
            error = "Unknown item type in ground objects.";
            return false;
        }
        if (!ValidItemAt(object, items, tick)) {
            error = "Invalid ground item for the saved clock or catalogue.";
            return false;
        }
        // Every owner below claims its serials in this same set, so one tool or cell can sit in
        // exactly one place of the whole world.
        if (!Containers::ClaimSerials(object.state, next_id, tick, identities)) {
            error = "A ground item shares a serial with another item or entity.";
            return false;
        }
    }
    const auto admit = [&](const GroundObject& item) {
        return item.id < next_id && ValidItemAt(item, items, tick) &&
               identities.insert(item.id).second &&
               Containers::ClaimSerials(item.state, next_id, tick, identities);
    };
    if (players && !players->actions().CheckItems([&](const GroundObject& item) {
            return (!items || items->FindByType(item.type)) && admit(item);
        })) {
        error = "module restore refused: actions (unknown or duplicate visitor item)";
        return false;
    }
    for (const auto& held : custody) {
        if (held.retained) {
            if (items && !items->FindByType(held.retained->type)) {
                error = "Checkpoint refused: unknown held item type.";
                return false;
            }
            if (!admit(*held.retained)) {
                error = "Invalid or duplicate held item.";
                return false;
            }
        }
    }
    for (const auto& block : blocks) {
        if (block.id == BodyPacks::kComponent) {
            const auto* traits = items ? &items->ContainerTraits() : nullptr;
            for (const auto& record : block.records) {
                if (!BodyPacks::Admit(record, traits, tick, error, next_id, &identities)) {
                    return false;
                }
            }
        } else if (block.id == Hearths::kComponent) {
            for (const auto& record : block.records) {
                if (!Hearths::Admit(record, items, tick, error)) {
                    return false;
                }
            }
        } else if (block.id == ThrownItems::kComponent) {
            for (const auto& record : block.records) {
                ThrownItem thrown;
                if (!ThrownItems::Decode(record, thrown)) {
                    error = "Invalid or duplicate item in flight.";
                    return false;
                }
                if (items && !items->FindByType(thrown.item.type)) {
                    error = "Checkpoint refused: unknown thrown item type.";
                    return false;
                }
                if (!admit(thrown.item)) {
                    error = "Invalid or duplicate item in flight.";
                    return false;
                }
            }
        }
    }
    for (const auto& container : containers) {
        // An anchor can only name a moment that has already happened.
        const auto rules = items ? items->Containers() : nullptr;
        if (container.state.charge_since_tick > tick ||
            (container.state.charge_since_tick != 0 &&
             !(rules && rules->chargers.contains(container.state.definition_id))) ||
            !Containers::ClaimSerials(container.state.store, next_id, tick, identities)) {
            error =
                "A container holds a serial that another owner has, or an impossible charge time.";
            return false;
        }
    }
    return true;
}

bool GameSession::OwnedSerialsUnique() const {
    // The same combined scan that admits a world: one serial in two places is one item copied.
    if (m_sessionPlayers) {
        return m_sessionPlayers->actions().ItemsFit(*this);
    }
    return SessionActions{}.ItemsFit(*this);
}

std::string GameSession::CarriedItems() const {
    std::string bytes;
    struct CarriedItem {
        body::BodyKey owner;
        const GroundObject* item;
    };
    std::vector<CarriedItem> hands;
    for (const auto& held : m_bodyCustody) {
        if (held.retained) {
            hands.push_back({held.object.parent, &*held.retained});
        }
    }
    std::ranges::sort(hands, [](const auto& left, const auto& right) {
        return body::CompareKeys(left.owner, right.owner) < 0;
    });
    for (const auto& [owner, item] : hands) {
        bytes.push_back('H');
        SessionBytes::Put(bytes, static_cast<std::uint8_t>(owner.kind));
        SessionBytes::Put(bytes, owner.id);
        SessionBytes::Put(bytes, owner.generation);
        SessionBytes::PutItem(bytes, *item);
    }
    if (m_sessionPlayers) {
        m_sessionPlayers->actions().AppendItems(bytes);
    }
    return bytes;
}

struct GameSession::PlayModules {
    Residents residents;
    Hearths hearths;
    LivingDanger danger;
    BodyNeedsModule needs{hearths, danger};
    BodyHealthModule health{hearths, needs};
    HunterAttacks hunters{hearths, health};
    ThrownItems thrown;
    LooseProps props;
    BodyPacks packs;
    WorldContainers containers;
};

bool GameSession::RegisterPlayModules(std::string& error) {
    return RegisterPlayModules(error, nullptr);
}

bool GameSession::RegisterPlayModules(std::string& error,
                                      std::shared_ptr<const World::PropCatalog> prop_kinds) {
    if (m_playModules) {
        error = "The play modules are already registered";
        return false;
    }
    // Kept after a refusal: a part that joined still refers to it.
    m_playModules = std::make_shared<PlayModules>();
    m_playModules->props.SetKinds(std::move(prop_kinds));
    m_playModules->hearths.SetItems(m_items);
    return m_playModules->residents.Register(*this, m_rootPath, error) &&
           m_playModules->hearths.Register(*this, error) &&
           m_playModules->danger.Register(*this, error) &&
           m_playModules->needs.Register(*this, error) &&
           m_playModules->health.Register(*this, error) &&
           m_playModules->hunters.Register(*this, error) &&
           m_playModules->thrown.Register(*this, error) &&
           m_playModules->props.Register(*this, error) &&
           m_playModules->packs.Register(*this, error) &&
           m_playModules->containers.Register(*this, error);
}

bool GameSession::IsPlayContent(std::string_view package) {
    return package == BodyPacks::kModule || package == LooseProps::kModule ||
           package == WorldContainers::kModule || package == Residents::kModule;
}

void GameSession::SetItems(std::shared_ptr<const luminumbra::game::ItemCatalogue> items) {
    m_items = std::move(items);
    if (m_playModules)
        m_playModules->hearths.SetItems(m_items);
    if (m_items && m_items->Containers())
        SetContainerTables(m_items->Containers()->tables);
}

const Luminumbra::Containers::ItemTraitsTable* GameSession::ItemContainerTraits() const {
    return m_items ? &m_items->ContainerTraits() : nullptr;
}

std::optional<Luminumbra::Containers::ItemTraitsTable>
GameSession::InstalledItemContainerTraits(const std::filesystem::path& root, std::string& error) {
    if (const auto items = luminumbra::game::ItemCatalogue::Installed(root, error))
        return items->ContainerTraits();
    return std::nullopt;
}

WorldContainers* GameSession::PlacedContainers() const {
    return m_playModules ? &m_playModules->containers : nullptr;
}

BodyPacks* GameSession::Packs() const {
    return m_playModules ? &m_playModules->packs : nullptr;
}

ThrownItems* GameSession::Thrown() const {
    return m_playModules ? &m_playModules->thrown : nullptr;
}

const BodyNeedsModule* GameSession::Needs() const {
    return m_playModules ? &m_playModules->needs : nullptr;
}

BodyHealthModule* GameSession::Health() const {
    return m_playModules ? &m_playModules->health : nullptr;
}

HunterAttacks* GameSession::Hunters() const {
    return m_playModules ? &m_playModules->hunters : nullptr;
}

SessionActionResult GameSession::MayEat(const body::BodyKey& owner,
                                        std::uint32_t type,
                                        Containers::ItemState state,
                                        std::optional<std::uint64_t> at) const {
    using Result = SessionActionResult;
    const auto* items = Items();
    const auto* item = items ? items->FindByType(type) : nullptr;
    const auto tick = at.value_or(GetSimulationTickCount());
    if (state.made_tick > tick || !state.Valid() || (item && !item->Accepts(state, 0))) {
        return Result::Unavailable;
    }
    if (item && item->Spoiled(state, tick)) {
        return Result::Spoiled;
    }
    if (BodyIsDown(owner)) {
        return Result::Down;
    }
    if (!item || item->food_milli == 0) {
        return Result::NotFood;
    }
    const auto* person = m_playModules ? m_playModules->needs.Find(owner.id) : nullptr;
    if (!person || std::ranges::find(m_meals, owner) != m_meals.end()) {
        return Result::Unavailable;
    }
    return BodyNeedsRules::Hungry(person->needs) ? Result::Done : Result::NotHungry;
}

SessionActionResult GameSession::EatItem(const body::BodyKey& owner,
                                         std::uint32_t type,
                                         Containers::ItemState state,
                                         std::optional<std::uint64_t> tick) {
    const auto may = MayEat(owner, type, state, tick);
    if (may != SessionActionResult::Done) {
        return may;
    }
    const auto food = Items()->FindByType(type)->food_milli * (kFullNeed / 1000);
    if (!m_playModules->needs.Eat(owner.id, food)) {
        return SessionActionResult::Unavailable;
    }
    m_meals.push_back(owner);
    return SessionActionResult::Done;
}

SessionActionResult GameSession::EatHeldItem(const body::BodyKey& owner,
                                             std::optional<std::uint64_t> tick) {
    using Result = SessionActionResult;
    const auto* held = HeldItemOf(owner);
    if (!held) {
        return BodyIsDown(owner) ? Result::Down : Result::NothingHeld;
    }
    const auto may = MayEat(owner, held->type, held->state, tick);
    if (may != Result::Done) {
        return may;
    }
    // Reserve the meal at the request tick. The hand clears only if feeding succeeds.
    const auto food = Items()->FindByType(held->type)->food_milli * (kFullNeed / 1000);
    if (!TransferHeldItem(owner, [this, owner, food](const GroundObject&) {
            return m_playModules->needs.Eat(owner.id, food);
        })) {
        return Result::Unavailable;
    }
    m_meals.push_back(owner);
    return Result::Done;
}

LooseProps* GameSession::Props() const {
    return m_playModules ? &m_playModules->props : nullptr;
}

std::span<const Hearth> GameSession::PlacedHearths() const {
    return m_playModules ? std::span<const Hearth>(m_playModules->hearths.All())
                         : std::span<const Hearth>();
}

Hearths* GameSession::Fires() const {
    return m_playModules ? &m_playModules->hearths : nullptr;
}

bool GameSession::PlaceLitHearth(const glm::vec3& position,
                                 std::uint32_t sky_open_milli,
                                 std::size_t logs,
                                 std::string& error) {
    if (!m_playModules || !m_worldSystem) {
        error = "No world with hearths is open";
        return false;
    }
    auto& hearths = m_playModules->hearths;
    const auto placed = hearths.Place(position, sky_open_milli, logs);
    if (!placed.ok()) {
        error = "The hearth cannot be placed there";
        return false;
    }
    // Ends when the bed is full or the pile is empty.
    while (hearths.Add(placed.id).ok()) {}
    if (hearths.Light(placed.id).ok())
        return true;
    error = "The hearth does not light";
    (void)hearths.Remove(placed.id);
    return false;
}

std::optional<std::size_t> GameSession::LayRiversideHearths(const std::filesystem::path& data_root,
                                                            std::string& error) {
    HearthSiteRules site_rules;
    if (!HearthSiteRules::Load(data_root, site_rules, error))
        return std::nullopt;
    const auto start = GetMetadata().spawnPoint;
    return LayHearthSites(*this, site_rules, start.x, start.z);
}

std::span<const Resident> GameSession::PlacedResidents() const {
    return m_playModules ? m_playModules->residents.All() : std::span<const Resident>{};
}

namespace {

constexpr std::int64_t kRadius = 300;
constexpr std::int64_t kHeight = 1800;
constexpr float kRadiusM = static_cast<float>(kRadius) / 1000.0f;
constexpr float kHeightM = static_cast<float>(kHeight) / 1000.0f;
constexpr std::int64_t kMaxY = 1'048'576'000;
constexpr int kSiteRings = 4;
constexpr int kSiteSpacing = 3;
constexpr std::size_t kResidentBytes = 8 + 4 + 4 + 8 + 4 + 4 + 1;

Vec3 Feet(const Resident& person) {
    const auto& p = person.position_mm;
    return Vec3(static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])) /
           1000.0f;
}

bool Overlap(const Resident& person, const Resident& other) {
    const auto& a = person.position_mm;
    const auto& b = other.position_mm;
    const auto x = a[0] - b[0], z = a[2] - b[2];
    return std::abs(a[1] - b[1]) < kHeight && x * x + z * z < 4 * kRadius * kRadius;
}

// What can stand in a resident's way, gathered once for all residents of one step or one
// placement search. Every check then only looks at this short list.
struct Near {
    struct Animal {
        Vec3 position;
        bool distant;
    };
    std::vector<WorldContainers::SolidBox> boxes;
    std::vector<Animal> animals;
};

Near GatherNear(GameSession& session, const Vec3& centre, float range) {
    Near nearby;
    if (const auto* containers = session.PlacedContainers())
        nearby.boxes = containers->SolidBoxesNear(centre, range);
    const entt::registry& registry = session.GetRegistry();
    const auto animals =
        registry.view<Components::CreatureComponent, Components::TransformComponent>();
    for (const auto entity : animals) {
        const auto& pos = animals.get<Components::TransformComponent>(entity).position;
        if (animals.get<Components::CreatureComponent>(entity).eaten ||
            std::abs(pos.x - centre.x) > range || std::abs(pos.z - centre.z) > range)
            continue;
        const auto* tier = registry.try_get<Components::CreatureCoarseComponent>(entity);
        nearby.animals.push_back({pos, tier && tier->tier == Components::CreatureTier::Coarse});
    }
    return nearby;
}

// How a footing is found. Walk: within a step of where the resident stood. Place: the first
// placement, from the generated ground, so that a site lies on untouched land. Reseat: a
// resident that lost its footing takes the real ground, edits included, wherever it is.
enum class Seat {
    Walk,
    Place,
    Reseat
};

// How far above the generated ground and above the resident a reseat starts looking for
// the surface, so that a heap raised over it is found by its top and not from inside.
constexpr std::int64_t kReseatRise = 8000;
// How many places of its route besides its own a resident that lost its footing looks at on one
// fixed tick.
constexpr std::size_t kReseatLooks = 6;

// The footing of a resident: dry, free of rock, and where the mode allows. Only
// owner-published edits and deterministic sites. Rendering and streaming may be at
// different stages on different peers.
bool Footing(GameSession& session, Resident& next, Seat seat) {
    const auto& world = *session.GetWorldSystem();
    if (seat == Seat::Reseat) {
        // A place whose ground is still where the resident stood is kept as it is, so that a
        // roof or a ledge raised over it by an edit is never taken for its floor. Only a place
        // whose ground moved further is looked for from above.
        Resident here = next;
        if (Footing(session, here, Seat::Walk)) {
            next = here;
            return true;
        }
    }
    auto& p = next.position_mm;
    auto start = p[1];
    std::int64_t look = p[1] + kHeight;
    if (seat != Seat::Walk) {
        const auto at = Feet(next);
        const float base = world.GetTerrainHeightAt(at.x, at.z);
        if (!std::isfinite(base) || std::abs(base) >= 1048576.0f)
            return false;
        const auto generated = std::llround(static_cast<double>(base) * 1000.0);
        if (seat == Seat::Place) {
            start = generated;
            look = generated + kHeight;
        } else {
            look = std::max<std::int64_t>(generated, p[1]) + kReseatRise;
        }
    }
    const auto ground = session.GroundBelowMm({p[0], look, p[2]});
    if (!ground || std::abs(*ground) >= kMaxY ||
        (seat != Seat::Reseat && std::abs(*ground - start) > 200))
        return false;
    p[1] = *ground;
    const auto feet = Feet(next);
    return feet.y > world.WaterLevelAt(feet.x, feet.z) && !World::RockBlocks(world, feet, kRadiusM);
}

// Nothing solid, no body and no animal where the resident stands.
bool Clear(GameSession& session, const Resident& next, const Near& nearby) {
    const auto feet = Feet(next);
    const auto touches = [&](const Vec3& low, const Vec3& high) {
        return feet.x + kRadiusM > low.x && feet.x - kRadiusM < high.x &&
               feet.z + kRadiusM > low.z && feet.z - kRadiusM < high.z &&
               feet.y + kHeightM > low.y && feet.y < high.y;
    };
    if (const auto* props = session.Props()) {
        for (const auto& box : props->Boxes(feet, 4.0)) {
            Vec3 low, high;
            body::detail::SolidAabb(box.solid, low, high);
            if (touches(low, high))
                return false;
        }
    }
    for (const auto& box : nearby.boxes) {
        if (touches(box.low, box.high))
            return false;
    }
    for (const auto& entry : session.BodyRoster().entries()) {
        if (Residents::OverlapsBody(
                {&next, 1}, entry.ledger.state(), entry.shapes, body::kDistanceSlackMm))
            return false;
    }
    for (const auto& animal : nearby.animals) {
        if (Residents::Blocks({&next, 1}, animal.position, animal.position, animal.distant))
            return false;
    }
    return true;
}

bool Settle(GameSession& session, Resident& next, Seat seat, const Near& nearby) {
    return Footing(session, next, seat) && Clear(session, next, nearby);
}

} // namespace

void Residents::Read(std::string_view bytes) {
    using namespace strict_json;
    const auto data = ParseStrict(bytes, 5);
    RequireKeys(data, {"schema", "place", "spawn_offset_m", "residents"});
    if (Text(data, "schema") != "luminumbra.residents.v1" ||
        !Props::Identifier(Text(data, "place")))
        Refuse("unknown resident schema or invalid place");
    const auto& offset = data.at("spawn_offset_m");
    RequireKeys(offset, {"x", "z"});
    m_offset = {static_cast<std::int32_t>(Number(offset, "x", -512, 512)),
                static_cast<std::int32_t>(Number(offset, "z", -512, 512))};
    const auto& rows = data.at("residents");
    if (!rows.is_array() || rows.empty() || rows.size() > kMaxResidents)
        Refuse("invalid resident count");
    std::vector<Definition> table;
    for (const auto& row : rows) {
        RequireKeys(
            row,
            {"id", "pack", "home_mm", "yaw_degrees", "idle_ticks", "walk_ticks", "speed_mm_s"});
        const auto& home = row.at("home_mm");
        RequireKeys(home, {"x", "z"});
        Definition def{.id = static_cast<std::uint32_t>(Number(row, "id", 1, 65535)),
                       .pack = Text(row, "pack"),
                       .x_mm = static_cast<std::int32_t>(Number(home, "x", -32000, 32000)),
                       .z_mm = static_cast<std::int32_t>(Number(home, "z", -32000, 32000)),
                       .yaw = static_cast<std::int32_t>(Number(row, "yaw_degrees", 0, 359)) * 256,
                       .idle_ticks = static_cast<std::uint32_t>(Number(row, "idle_ticks", 1, 3600)),
                       .walk_ticks = static_cast<std::uint32_t>(Number(row, "walk_ticks", 1, 600)),
                       .speed_mm_s =
                           static_cast<std::int32_t>(Number(row, "speed_mm_s", 200, 1800))};
        if (!Props::Identifier(def.pack) || (!table.empty() && table.back().id >= def.id))
            Refuse("invalid pack name or unordered resident ids");
        for (const auto& previous : table) {
            const std::int64_t x = previous.x_mm - def.x_mm, z = previous.z_mm - def.z_mm;
            if (x * x + z * z < 4 * kRadius * kRadius)
                Refuse("resident homes overlap");
        }
        table.push_back(std::move(def));
    }
    const auto canonical = data.dump();
    m_digest = Core::Fnv1a64(canonical.data(), canonical.size(), Core::kFnv1a64StandardBasis);
    if (!m_digest)
        Refuse("invalid resident digest");
    // The farthest a resident can be from its site, with a margin, for the short list of
    // things that can stand in its way.
    double reach_mm = 0.0;
    for (const auto& def : table) {
        reach_mm =
            std::max(reach_mm,
                     std::hypot(static_cast<double>(def.x_mm), static_cast<double>(def.z_mm)) +
                         static_cast<double>(def.walk_ticks) * def.speed_mm_s / body::kTickDivisor);
    }
    m_reachM = static_cast<float>(reach_mm / 1000.0) + 2.0f;
    m_table = std::move(table);
    m_people.reserve(m_table.size());
}

void Residents::Pose(const Definition& def, const Site& site, Resident& person) {
    person.id = def.id;
    person.pack = def.pack;
    person.yaw =
        (def.yaw + (person.returning ? body::kYawUnitsPerTurn / 2 : 0)) % body::kYawUnitsPerTurn;
    // Absolute distance from home keeps a non-integral step from drifting on each circuit.
    const auto distance =
        body::RoundDiv(std::int64_t{person.progress} * def.speed_mm_s, body::kTickDivisor);
    const auto offset = body::RotateYaw(body::RotationOf(def.yaw), {0, 0, distance});
    person.position_mm[0] = 1000LL * site[0] + def.x_mm + offset.x;
    person.position_mm[2] = 1000LL * site[1] + def.z_mm + offset.z;
}

bool Residents::Place(GameSession& session) {
    const auto spawn = World::TerrainSpawn(*session.GetWorldSystem());
    const auto nearby = GatherNear(session,
                                   Vec3(spawn.x + static_cast<float>(m_offset[0]),
                                        0.0f,
                                        spawn.z + static_cast<float>(m_offset[1])),
                                   m_reachM + static_cast<float>(kSiteRings * kSiteSpacing));
    for (int r = 0; r <= kSiteRings; ++r) {
        for (int z = -r; z <= r; ++z) {
            for (int x = -r; x <= r; ++x) {
                if (std::max(std::abs(x), std::abs(z)) != r)
                    continue;
                const Site site{static_cast<int>(spawn.x) + m_offset[0] + x * kSiteSpacing,
                                static_cast<int>(spawn.z) + m_offset[1] + z * kSiteSpacing};
                m_people.clear();
                for (const auto& def : m_table) {
                    Resident person;
                    person.idle_left = def.idle_ticks;
                    Pose(def, site, person);
                    if (!Settle(session, person, Seat::Place, nearby))
                        break;
                    // Keep at least the beginning of each walk open.
                    Resident ahead = person;
                    ahead.progress = std::min(def.walk_ticks, 15u);
                    Pose(def, site, ahead);
                    if (!Settle(session, ahead, Seat::Walk, nearby))
                        break;
                    m_people.push_back(person);
                }
                if (m_people.size() == m_table.size()) {
                    m_site = site;
                    return true;
                }
            }
        }
    }
    m_people.clear();
    return false;
}

void Residents::Advance(GameSession& session) {
    if (!session.GetWorldSystem())
        return;
    // Both a failed placement and a resident that lost its footing try again on the same
    // ticks everywhere, so a peer that joined from a checkpoint agrees with the others.
    const bool retry = session.GetSimulationTickCount() % kRetryTicks == 0;
    if (m_people.empty()) {
        const auto& entries = session.BodyRoster().entries();
        if (retry && std::ranges::any_of(entries, [](const auto& entry) {
                return entry.ledger.state().key.kind == body::BodyKind::Avatar;
            }))
            (void)Place(session);
        return;
    }
    // Only gathered when something needs it: a resident that stands still on firm ground
    // asks for nothing, so a world of idle residents does no scan of the animals and containers.
    std::optional<Near> gathered;
    const auto nearby = [&]() -> const Near& {
        if (!gathered)
            gathered = GatherNear(session, Vec3(m_site[0], 0.0f, m_site[1]), m_reachM);
        return *gathered;
    };
    const auto free_of_others = [&](const Resident& next) {
        return std::ranges::none_of(m_people, [&](const Resident& other) {
            return next.id != other.id && Overlap(next, other);
        });
    };
    for (std::size_t i = 0; i < m_people.size(); ++i) {
        auto& person = m_people[i];
        const auto& def = m_table[i];
        if (person.idle_left) {
            --person.idle_left;
            // The ground can change under a resident that stands still. It is looked at on the
            // fixed ticks, the same ones on every peer, and on the last tick of the rest, so
            // that a rest shorter than a fixed interval is looked at as well.
            if (!retry && person.idle_left != 0)
                continue;
            Resident now = person;
            if (Footing(session, now, Seat::Walk)) {
                if (now.position_mm[1] == person.position_mm[1])
                    continue;
                if (Clear(session, now, nearby()) && free_of_others(now)) {
                    person.position_mm[1] = now.position_mm[1];
                    continue;
                }
            }
            // Take the nearest place of the route that is open. The resident's own place always
            // comes first, so a small dig lowers it where it stands. Of the others, the ends and
            // then every step of fifteen ticks, a few are looked at on one fixed tick to keep its
            // cost small; the window moves on at each fixed tick until all have been looked at.
            std::vector<std::uint32_t> others{0, def.walk_ticks};
            for (std::uint32_t step = 15; step < def.walk_ticks; step += 15)
                others.push_back(step);
            const auto first = static_cast<std::size_t>(
                (session.GetSimulationTickCount() / kRetryTicks) * kReseatLooks % others.size());
            for (std::size_t look = 0; look <= std::min(kReseatLooks, others.size()); ++look) {
                const auto progress =
                    look == 0 ? person.progress : others[(first + look - 1) % others.size()];
                Resident seat = person;
                seat.progress = progress;
                seat.returning =
                    progress == 0 ? false : (progress == def.walk_ticks ? true : person.returning);
                Pose(def, m_site, seat);
                if (!Settle(session, seat, Seat::Reseat, nearby()) || !free_of_others(seat))
                    continue;
                person = seat;
                person.idle_left = def.idle_ticks;
                break;
            }
            continue;
        }
        Resident next = person;
        next.progress = person.returning ? person.progress - 1 : person.progress + 1;
        Pose(def, m_site, next);
        if (Settle(session, next, Seat::Walk, nearby()) && free_of_others(next)) {
            person = next;
            if (person.progress != 0 && person.progress != def.walk_ticks)
                continue;
        }
        // At an obstacle, pause and retrace the part already walked. At an endpoint
        // that is still blocked, keep waiting instead of leaving the route.
        person.returning =
            person.progress == def.walk_ticks || (person.progress != 0 && !person.returning);
        person.idle_left = def.idle_ticks;
        Pose(def, m_site, person);
    }
}

bool Residents::Blocks(std::span<const Resident> people,
                       const glm::vec3& from,
                       const glm::vec3& to,
                       bool horizontal_only) {
    // Sweep the animal's feet through the standing volume expanded by its capsule.
    // Include the entire segment, including a fast flyer crossing in one tick.
    constexpr double kCombinedRadius = static_cast<double>(kRadius) / 1000.0 + 0.4;
    constexpr double kTop = static_cast<double>(kHeight) / 1000.0;
    constexpr double kAnimalHeight = 2.6;
    for (const auto& person : people) {
        const glm::dvec3 start = glm::dvec3(from) - glm::dvec3(Feet(person));
        const glm::dvec3 delta = glm::dvec3(to) - glm::dvec3(from);
        double first = 0.0, last = 1.0;
        if (!horizontal_only) {
            if (delta.y == 0.0) {
                if (start.y >= kTop || start.y <= -kAnimalHeight)
                    continue;
            } else {
                const double low = (-kAnimalHeight - start.y) / delta.y;
                const double high = (kTop - start.y) / delta.y;
                first = std::max(first, std::min(low, high));
                last = std::min(last, std::max(low, high));
                if (first > last)
                    continue;
            }
        }
        const double length = delta.x * delta.x + delta.z * delta.z;
        const double dot = start.x * delta.x + start.z * delta.z;
        const double t = length > 0 ? std::clamp(-dot / length, first, last) : first;
        const double dx = start.x + t * delta.x, dz = start.z + t * delta.z;
        if (dx * dx + dz * dz < kCombinedRadius * kCombinedRadius)
            return true;
    }
    return false;
}

bool Residents::OverlapsBody(std::span<const Resident> people,
                             const body::BodyState& state,
                             const body::SweepShapeSet& shapes,
                             std::int64_t below_mm) {
    if (people.empty())
        return false;
    const auto box = body::PathBoxOf(state, shapes, 10);
    body::CandidateSet nearby;
    body::WorkBudget budget;
    auto fault = Gather(people, box, nearby, budget);
    if (fault != body::SweepFault::None || !nearby.count)
        return fault != body::SweepFault::None;
    const auto gap =
        body::Separation(shapes, {state.position_mm, state.yaw}, nearby.view(), 0, fault);
    return fault != body::SweepFault::None || gap < below_mm;
}

body::SweepFault Residents::Gather(std::span<const Resident> people,
                                   const body::PathBox& box,
                                   body::CandidateSet& scene,
                                   body::WorkBudget& budget) {
    const auto before = scene.count;
    for (const auto& person : people) {
        const auto& p = person.position_mm;
        if (p[0] + kRadius < box.min_mm[0] || p[0] - kRadius > box.max_mm[0] ||
            p[2] + kRadius < box.min_mm[2] || p[2] - kRadius > box.max_mm[2] ||
            p[1] + kHeight < box.min_mm[1] || p[1] > box.max_mm[1])
            continue;
        body::SweepShapeSet standing;
        standing.count = 1;
        standing.shapes.front() = {.role = body::kObstacleRole,
                                   .a = {0, kRadius, 0},
                                   .b = {0, kHeight - kRadius, 0},
                                   .radius = kRadius};
        const auto fault =
            body::BodyCandidates(person.Key(), standing, p, person.yaw, {}, 0, scene, budget);
        if (fault != body::SweepFault::None)
            return fault;
    }
    if (scene.count != before)
        body::FinalizeCandidates(scene);
    return scene.fault;
}

bool Residents::Decode(std::span<const ComponentRecord> records,
                       std::span<Resident> people,
                       Site& site) const {
    if (records.size() != m_table.size() || people.size() < records.size())
        return false;
    try {
        for (std::size_t i = 0; i < records.size(); ++i) {
            const auto& def = m_table[i];
            Props::Codec::Reader in{records[i].bytes};
            if (records[i].entity != def.id || in.get<std::uint64_t>() != m_digest)
                return false;
            const Site home{in.get<std::int32_t>(), in.get<std::int32_t>()};
            if (i && site != home)
                return false;
            site = home;
            // TerrainSpawn searches at most 64 rings of 16 metres about (8, 8).
            for (std::size_t axis = 0; axis < site.size(); ++axis) {
                const auto relative = std::int64_t{site[axis]} - m_offset[axis] - 8;
                bool reachable = false;
                for (int step = -kSiteRings; step <= kSiteRings; ++step) {
                    const auto spawn = relative - step * kSiteSpacing;
                    if (spawn % 16 == 0 && std::abs(spawn) <= 64 * 16) {
                        reachable = true;
                        break;
                    }
                }
                if (!reachable)
                    return false;
            }
            auto& p = people[i];
            const auto y = in.get<std::int64_t>();
            p.progress = in.get<std::uint32_t>();
            p.idle_left = in.get<std::uint32_t>();
            const auto direction = in.get<std::uint8_t>();
            in.finish();
            if (y <= -kMaxY || y >= kMaxY || p.progress > def.walk_ticks ||
                p.idle_left > def.idle_ticks || direction > 1 || (p.progress == 0 && direction) ||
                (p.progress == def.walk_ticks && !direction))
                return false;
            p.position_mm[1] = y;
            p.returning = direction != 0;
            Pose(def, site, p);
            for (const auto& other : people.first(i))
                if (Overlap(p, other))
                    return false;
        }
    } catch (const Props::Codec::Invalid&) {
        return false;
    }
    return true;
}

ComponentCodec Residents::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = 1;
    codec.state = this;
    codec.max_record_bytes =
        kMaxResidents * (kResidentBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        const auto& own = *static_cast<const Residents*>(state);
        for (const auto& person : own.m_people) {
            Props::Codec::Writer writer;
            writer.put(own.m_digest);
            writer.put(own.m_site[0]);
            writer.put(own.m_site[1]);
            writer.put(person.position_mm[1]);
            writer.put(person.progress);
            writer.put(person.idle_left);
            writer.put(static_cast<std::uint8_t>(person.returning));
            out.push_back({person.id, std::move(writer.bytes)});
        }
        return true;
    };
    codec.validate_with_state =
        [](const void* state, std::span<const ComponentRecord> records, std::string& error) {
            std::array<Resident, kMaxResidents> people{};
            Site site{};
            if (static_cast<const Residents*>(state)->Decode(records, people, site))
                return true;
            error = "Invalid resident roster, place or routine";
            return false;
        };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<Residents*>(state);
            own.m_site = {};
            own.m_people.resize(records.size()); // reserved on registration
            if (!records.empty())
                (void)own.Decode(records, own.m_people, own.m_site);
        };
    return codec;
}

bool Residents::Register(SessionModuleHost& host,
                         const std::filesystem::path& root,
                         std::string& error) {
    Persistence::SavedInputFile file(root / kPath);
    if (file.missing())
        return true;
    try {
        std::string bytes;
        if (!file.read(bytes, 16384))
            strict_json::Refuse("cannot read bounded resident table");
        Read(bytes);
    } catch (const std::exception& e) {
        error = std::string(kPath) + " " + e.what();
        return false;
    }
    SessionModule module;
    module.state = this;
    module.reports_plant_edits = true;
    module.content_digest = m_digest;
    module.components = {Codec()};
    module.tasks = {{.id = "residents.step",
                     .phase = "Completion",
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         static_cast<Residents*>(state)->Advance(context.session);
                     }}};
    // Components restore first. Also bind an empty checkpoint to its exact definitions.
    module.checkpoint =
        SessionModuleState{.version = 1,
                           .max_bytes = 9,
                           .state = this,
                           .capture =
                               [](const void* state, std::string& bytes) {
                                   const auto& own = *static_cast<const Residents*>(state);
                                   Props::Codec::Writer writer;
                                   writer.put(own.m_digest);
                                   writer.put(static_cast<std::uint8_t>(own.m_people.size()));
                                   bytes = std::move(writer.bytes);
                                   return true;
                               },
                           .restore =
                               [](void* state, std::string_view bytes) {
                                   const auto& own = *static_cast<const Residents*>(state);
                                   Props::Codec::Reader in{bytes};
                                   return bytes.size() == 9 &&
                                          in.get<std::uint64_t>() == own.m_digest &&
                                          in.get<std::uint8_t>() == own.m_people.size();
                               }};
    if (host.RegisterModule(kModule, std::move(module)) == SessionModuleResult::Ok)
        return true;
    error = "Residents could not join the session";
    return false;
}

} // namespace Luminumbra::world
