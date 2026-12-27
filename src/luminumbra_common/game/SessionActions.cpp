#include "SessionActions.h"
#include "../world/Hearths.h"

#include "../components/PlantComponents.h"
#include "../components/SimulationIdentityComponent.h"
#include "../core/IntegerPrimitives.h"
#include "../core/Log.h"
#include "../foliage/SpeciesRegistry.h"
#include "../net/SessionJoinProtocol.h"
#include "../systems/FarmingSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "../systems/WildTrees.h"
#include "../world/BodyHealth.h"
#include "../world/BodyPacks.h"
#include "../world/GameSession.h"
#include "../world/HunterAttacks.h"
#include "../world/LooseProps.h"
#include "../world/WorldContainers.h"
#include "HarvestItems.h"
#include "LiveCombat.h"
#include "SettledEye.h"
#include "ThrownItems.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <set>
#include <utility>

namespace Luminumbra::world {

struct SessionSeeds {
    std::vector<luminumbra::foliage::SpeciesTemplate> species;
    std::uint64_t digest = 0;
};

namespace {
using Kind = SessionActionKind;
using Result = SessionActionResult;
using luminumbra::foliage::FarmingController;

constexpr float kDefaultEyeHeight = 1.7f;
// The reach of an action that points at nothing; every real reach is far below it.
constexpr float kNoReachLimit = 1.0e6f;
constexpr float kItemRadius = 1.0f;
constexpr float kHandHeight = 1.4f; // a throw starts here
constexpr float kBodyHeight = 1.8f;
constexpr float kBodyRadius = 0.5f;
constexpr std::uint64_t kActionTicks = kSessionActionTicks;
constexpr std::uint16_t kMaxCount = 999;

using SessionBytes::Get;
using SessionBytes::GetItem;
using SessionBytes::Put;
using SessionBytes::PutItem;

std::uint64_t SpeciesDigest(const std::vector<luminumbra::foliage::SpeciesTemplate>& species) {
    std::string bytes;
    for (const auto& entry : species) {
        Put(bytes, static_cast<std::uint32_t>(entry.id.size()));
        bytes += entry.id;
        Put(bytes, static_cast<std::uint8_t>(entry.perennial));
        Put(bytes, entry.lifespan_ticks);
        for (std::size_t i = 0; i < entry.gene_lo.size(); ++i) {
            Put(bytes, std::bit_cast<std::uint32_t>(entry.gene_lo[i]));
            Put(bytes, std::bit_cast<std::uint32_t>(entry.gene_hi[i]));
        }
    }
    return Core::Fnv1a64(bytes.data(), bytes.size(), Core::kFnv1a64StandardBasis);
}

// The first free place, counted from the one in the hand.
std::optional<std::uint8_t> FreePlace(const SessionActions::Player& player) {
    for (std::size_t i = 0; i < player.items.size(); ++i) {
        const auto place = (player.in_hand + i) % player.items.size();
        if (!player.items[place])
            return static_cast<std::uint8_t>(place);
    }
    return std::nullopt;
}

struct Actor {
    GameSession& session;
    std::span<const World::PlayerAvatar> avatars;
    const World::SessionRoster& roster;
    const World::SessionRoster::Entry& self;
    std::uint64_t tick;
    const SessionAction& action;
    Vec3 aim;
    SessionActions::Player& player;
    const std::vector<luminumbra::foliage::SpeciesTemplate>& species;
    SessionDeed& deed;
    // At the departure limit a pickup can still move a waiting drop into a free slot.
    SessionActions* waiting;
    const luminumbra::game::RaceBody* race = nullptr;
    // What the player expected to find; null for an ordinary action.
    const SessionGuard* guard = nullptr;
    LooseProps* const props = session.Props();

    void Handled(const GroundObject& item) const {
        deed.item = item.id;
        deed.item_type = item.type;
    }

    PropWalker Hand() const {
        return {.body = self.body.id, .feet = glm::dvec3(avatars[self.avatar].position)};
    }

    static Result Answer(PropRefusal refusal) {
        switch (refusal) {
            case PropRefusal::None:
                return Result::Done;
            case PropRefusal::NothingThere:
                return Result::NothingThere;
            case PropRefusal::TooFar:
                return Result::TooFar;
            case PropRefusal::TooHeavy:
                return Result::TooHeavy;
            case PropRefusal::HandsFull:
                return Result::HandsFull;
            case PropRefusal::Taken:
                return Result::Taken;
            case PropRefusal::NothingHeld:
                return Result::NothingHeld;
            case PropRefusal::Full:
                break;
        }
        return Result::Unavailable;
    }

    Result EditGround(bool fill) const {
        // Ground must not grow into anybody.
        const auto touched = [&](const World::PlayerAvatar& avatar) {
            Vec3 nearest = avatar.position;
            nearest.y = std::clamp(aim.y, nearest.y, nearest.y + kBodyHeight);
            return glm::distance(nearest, aim) < kSessionDigRadius + kBodyRadius;
        };
        if (fill && std::ranges::any_of(avatars, touched))
            return Result::Occupied;
        return session.EditTerrain(aim, kSessionDigRadius, fill) ? Result::Done
                                                                 : Result::Unavailable;
    }

    Result Plant() const {
        const auto found = std::ranges::find_if(species, [&](const auto& entry) {
            return luminumbra::foliage::SpeciesId16(entry.id) == action.subject;
        });
        const auto* world = session.GetWorldSystem();
        if (found == species.end() || !world)
            return Result::Unsupported;
        if (player.seeds == 0)
            return Result::NoSeeds;
        Vec3 at = aim;
        at.y = world->GetTerrainHeightAt(at.x, at.z);
        auto rng = luminumbra::core::DeterministicRng::seeded(
            luminumbra::foliage::kPlantSeedOffset,
            (std::uint64_t{std::bit_cast<std::uint32_t>(action.aim_mm[0])} << 32U) |
                std::bit_cast<std::uint32_t>(action.aim_mm[2]),
            tick);
        FarmingController farm{.seeds = player.seeds};
        if (farm.Seed(session.GetRegistry(), at, *found, rng, tick) == entt::null)
            return Result::Unavailable;
        --player.seeds;
        return Result::Done;
    }

    Result Tend() const {
        auto& registry = session.GetRegistry();
        const auto* world = session.GetWorldSystem();
        if (!world)
            return Result::Unsupported;
        const auto plant = luminumbra::foliage::TendedPlantAt(registry, *world, aim, tick);
        if (plant == entt::null)
            return Result::NothingThere;
        FarmingController farm{.seeds = player.seeds};
        if (action.kind == Kind::Water)
            return farm.Water(registry, plant) ? Result::Done : Result::Unavailable;
        if (action.kind == Kind::Fertilize)
            return farm.Fertilize(registry, plant) ? Result::Done : Result::Unavailable;
        if (!luminumbra::game::HarvestIntoWorld(session, farm, plant).harvestable)
            return Result::NotRipe;
        player.seeds = static_cast<std::uint16_t>(std::clamp(farm.seeds, 0, int{kMaxCount}));
        player.harvests = std::min<std::uint16_t>(player.harvests + 1U, kMaxCount);
        return Result::Done;
    }

    Result PickUp() const {
        const auto& store = session.GetGroundObjects();
        constexpr auto kReach = static_cast<std::int64_t>(kItemRadius * 1000.0f);
        auto best = kReach * kReach + 1;
        std::uint64_t chosen = 0;
        const auto visit = [&](const GroundObject& item) {
            const std::int64_t x = item.x_mm - action.aim_mm[0];
            const std::int64_t y = item.y_mm - action.aim_mm[1];
            const std::int64_t z = item.z_mm - action.aim_mm[2];
            if (std::max({std::abs(x), std::abs(y), std::abs(z)}) > kReach)
                return;
            const auto distance = x * x + y * y + z * z;
            if (distance < best || (distance == best && item.id < chosen)) {
                best = distance;
                chosen = item.id;
            }
        };
        // The aim is close to at most four regions.
        std::vector<RegionKey> regions;
        for (const auto x : {-kReach, kReach}) {
            for (const auto z : {-kReach, kReach}) {
                GroundObject probe;
                probe.x_mm = action.aim_mm[0] + x;
                probe.z_mm = action.aim_mm[2] + z;
                const auto key = GroundObjectStore::region_of(probe);
                if (std::ranges::find(regions, key) == regions.end())
                    regions.push_back(key);
            }
        }
        if (waiting) {
            std::ranges::for_each(waiting->WaitingDrops(), visit);
        } else {
            for (const auto& key : regions) {
                store.for_each_in_region(key, visit);
            }
        }
        // A prop takes no place among the items. Whichever is nearer to the aim is meant.
        if (const auto prop = props ? props->NearestTo(glm::dvec3(aim)) : std::nullopt) {
            const auto away = props->CenterOf(*prop) - glm::dvec3(aim);
            if (chosen == 0 || glm::dot(away, away) * 1e6 < static_cast<double>(best))
                return Answer(props->PickUp(Hand(), glm::dvec3(aim)).refusal);
        }
        const auto place = FreePlace(player);
        if (!place || (waiting && chosen == 0)) {
            return Result::HandsFull;
        }
        if (chosen == 0) {
            return Result::NothingThere;
        }
        player.items[*place] =
            waiting ? waiting->TakeWaitingDrop(chosen) : session.TakeGroundObject(chosen);
        if (!player.items[*place]) {
            return Result::Unavailable;
        }
        Handled(*player.items[*place]);
        if (!player.items[player.in_hand])
            player.in_hand = *place;
        return Result::Done;
    }

    Result Throw() const {
        if (props && props->HeldBy(self.body.id))
            return Answer(props->Release(Hand(), glm::dvec3(aim)).refusal);
        auto& held = player.items[player.in_hand];
        if (!held)
            return Result::NothingHeld;
        const auto hand =
            SessionActionAim(avatars[self.avatar].position + Vec3(0.0f, kHandHeight, 0.0f));
        if (!hand)
            return Result::Unavailable;
        auto item = *held;
        item.x_mm = (*hand)[0];
        item.y_mm = (*hand)[1];
        item.z_mm = (*hand)[2];
        auto* const thrown = session.Thrown();
        if (!thrown || !thrown->Throw(self.player, item, action.aim_mm))
            return Result::Unavailable;
        Handled(item);
        held.reset();
        return Result::Done;
    }

    Result Equip() const {
        if (action.subject >= player.items.size())
            return Result::Unsupported;
        const auto& item = player.items[action.subject];
        if (!item)
            return Result::NothingHeld;
        player.in_hand = static_cast<std::uint8_t>(action.subject);
        Handled(*item);
        return Result::Done;
    }

    static Result Answer(const HearthResult& result) {
        switch (result.refusal) {
            case HearthRefusal::None:
                return Result::Done;
            case HearthRefusal::NoHearth:
            case HearthRefusal::NothingCooking:
                return Result::NothingThere;
            case HearthRefusal::NeedsItem:
                return Result::NothingHeld;
            case HearthRefusal::NotForTheFire:
            case HearthRefusal::NoPlace:
                return Result::NotAccepted;
            case HearthRefusal::PlaceBusy:
                return Result::NoRoom;
            case HearthRefusal::HandsFull:
                return Result::HandsFull;
            case HearthRefusal::GoneOff:
                return Result::Spoiled;
            case HearthRefusal::NoCookingTable:
                return Result::Unsupported;
            default:
                break;
        }
        return Result::Unavailable;
    }

    // The thing in the hand goes onto the fire: fuel onto the bed, raw food onto a place. What
    // the body holds comes first, then what the player carries. A refusal leaves it in the hand.
    Result
    FeedFire(Hearths& fires, std::uint32_t id, std::uint8_t place, const glm::vec3& at) const {
        if (const auto* held = session.HeldItemOf(self.body)) {
            Handled(*held);
            const auto given = fires.GiveFromHand(session, self.body, id, at, place);
            if (given.refusal != HearthRefusal::NotForTheFire)
                return Answer(given);
        }
        auto& carried = player.items[player.in_hand];
        if (!carried)
            return Result::NothingHeld;
        Handled(*carried);
        const auto given = fires.Give(id, at, carried->type, carried->state, tick, place);
        if (given.ok())
            carried.reset();
        return Answer(given);
    }

    // The hearths are a module of their own, so the fire answers in the tick that comes next.
    // Done says that the player reached it. Only feeding and collecting answer at once, because
    // they move an item and must not lose it.
    Result TendFire() const {
        const std::uint32_t id = action.subject & 255u;
        const std::uint32_t act = (action.subject >> 8) & 255u;
        const std::uint32_t place = (action.subject >> 16) & 255u;
        const bool feeds = act == static_cast<std::uint32_t>(HearthAction::Give);
        if (id == 0 || id > Hearths::kMaxHearths || (action.subject >> 24) != 0 ||
            act > static_cast<std::uint32_t>(HearthAction::Collect) || (place != 0 && !feeds) ||
            place > luminumbra::game::kCookPlaces)
            return Result::Unsupported;
        if (feeds || act == static_cast<std::uint32_t>(HearthAction::Collect)) {
            auto* const fires = session.Fires();
            if (!fires)
                return Result::Unsupported;
            const glm::vec3 at = glm::vec3(static_cast<float>(action.aim_mm[0]),
                                           static_cast<float>(action.aim_mm[1]),
                                           static_cast<float>(action.aim_mm[2])) *
                                 0.001f;
            return feeds ? FeedFire(*fires, id, static_cast<std::uint8_t>(place), at)
                         : Answer(fires->CollectToHand(session, self.body, id, at));
        }
        const auto sent = session.SubmitCommand(
            HearthTendCommand(id, static_cast<HearthAction>(act), action.aim_mm),
            {Commands::EntryPoint::Headless,
             Commands::Authority::Authoritative,
             Commands::Permission::Modify,
             session.BodyRoster().Find(self.body) ? self.body.id : 0});
        return sent.status == Commands::Status::Queued || sent.status == Commands::Status::Ok
                   ? Result::Done
                   : Result::Unavailable;
    }

    // The hand of the body comes first, then what the player carries.
    Result Eat() const {
        const auto& custody = session.BodyCustody();
        const auto held = std::ranges::find_if(
            custody, [&](const auto& item) { return item.object.parent == self.body; });
        if (held != custody.end()) {
            if (const auto& item = held->retained)
                Handled(*item);
        }
        const auto result = session.EatHeldItem(self.body, tick);
        auto& carried = player.items[player.in_hand];
        if (!carried || (result != Result::NothingHeld && result != Result::NotFood))
            return result;
        Handled(*carried);
        const auto eaten = session.EatItem(self.body, carried->type, carried->state, tick);
        if (eaten == Result::Done)
            carried.reset();
        return eaten;
    }

    static Result Answer(ContainerAnswer answer) {
        switch (answer) {
            case ContainerAnswer::Done:
                return Result::Done;
            case ContainerAnswer::NothingThere:
                return Result::NothingThere;
            case ContainerAnswer::TooFar:
                return Result::TooFar;
            case ContainerAnswer::NotOpen:
                return Result::NotOpen;
            case ContainerAnswer::NoRoom:
            case ContainerAnswer::PackFull:
                return Result::NoRoom;
            case ContainerAnswer::Refused:
                return Result::NotAccepted;
            case ContainerAnswer::HandsFull:
                return Result::HandsFull;
            case ContainerAnswer::NothingHeld:
                return Result::NothingHeld;
            case ContainerAnswer::Stale:
                return Result::Stale;
            case ContainerAnswer::Unavailable:
                break;
        }
        return Result::Unavailable;
    }

    Result UseContainer(ContainerAct act) const {
        auto* const containers = session.PlacedContainers();
        return containers ? Answer(containers->Use(
                                self.body, ContainerRequestOf(act, action.subject), guard, tick))
                          : Result::Unsupported;
    }

    // The socket operations are decided in one place for solo and shared worlds.
    Result SocketOperation() const {
        auto* const packs = session.Packs();
        if (!packs || !guard) {
            return Result::Unsupported;
        }
        const auto* before = session.HeldItemOf(self.body);
        if (before) {
            Handled(*before);
        }
        return packs->Socket(self.body, action.kind, *guard, tick);
    }

    Result UsePack(PackAct act) const {
        auto* const packs = session.Packs();
        return packs ? packs->Use(self.body, PackRequestOf(act, action.subject), tick, guard)
                     : Result::Unsupported;
    }

    // Making and repairing keep the player busy for as long as the table says.
    Result UseWork(PackAct act) const {
        auto* const packs = session.Packs();
        if (!packs)
            return Result::Unsupported;
        const auto request = PackRequestOf(act, action.subject);
        const auto result = packs->Use(self.body, request, tick);
        if (result == Result::Done)
            player.ready_tick = packs->WorkEnd(request, tick);
        return result;
    }

    // A tool of the pack that does this job wears, and a new one is quick: see game/PackMaking.h.
    // With bare hands the job takes kActionTicks, as it always did.
    void UseGroundTool(std::string_view job) const {
        if (auto* const packs = session.Packs())
            if (const auto ticks =
                    packs->WearTool(self.body, job, static_cast<std::uint32_t>(kActionTicks)))
                player.ready_tick = tick + *ticks;
    }

    // The ray of the player starts at the eye of its body after the stance and the pitch have
    // settled, see SettledEye.h. That is the point the player aimed from, and it is worked out
    // from the committed body, so the host and every guest have it alike.
    bool InReach() const {
        // An action that points at nothing (the choice of the item in the hand) has no reach.
        if (SessionActionReach(action.kind) >= kNoReachLimit)
            return true;
        const auto reach_mm =
            static_cast<std::int64_t>(std::lround(SessionActionReach(action.kind) * 1000.0f));
        const auto* entry = session.BodyRoster().Find(self.body);
        if (!entry) {
            // A player without a body in the roster reaches from where it stands, as before.
            const float height =
                race ? static_cast<float>(race->eye_height_mm) * 0.001f : kDefaultEyeHeight;
            const Vec3 eye = avatars[self.avatar].position + Vec3(0.0f, height, 0.0f);
            return glm::distance(eye, aim) <= SessionActionReach(action.kind);
        }
        auto eye = luminumbra::game::SettleEye(race, entry->ledger.state());
        if (eye.eye != eye.axis) {
            constexpr std::int64_t kMargin = 250;
            luminumbra::body::PathBox box;
            box.min_mm = {std::min(eye.axis.x, eye.eye.x) - kMargin,
                          std::min(eye.axis.y, eye.eye.y) - kMargin,
                          std::min(eye.axis.z, eye.eye.z) - kMargin};
            box.max_mm = {std::max(eye.axis.x, eye.eye.x) + kMargin,
                          std::max(eye.axis.y, eye.eye.y) + kMargin,
                          std::max(eye.axis.z, eye.eye.z) + kMargin};
            luminumbra::body::CandidateSet cover;
            luminumbra::body::WorkBudget budget;
            if (session.GatherBodyScene(box, cover, budget, std::nullopt))
                luminumbra::body::FinalizeCandidates(cover);
            luminumbra::game::HoldBack(eye, cover, budget);
        }
        return luminumbra::game::Reaches(eye, action.aim_mm, reach_mm);
    }

    Result ChooseDeathCost(BodyHealthModule* health) const {
        return action.subject < kDeathCosts && health &&
                       health->Choose(self.body.id, static_cast<DeathCost>(action.subject))
                   ? Result::Done
                   : Result::Unsupported;
    }

    Result Watch() const {
        auto* const hunters = session.Hunters();
        return action.subject <= 1 && hunters &&
                       hunters->SetWatching(self.body.id, action.subject == 1)
                   ? Result::Done
                   : Result::Unsupported;
    }

    Result Run() const {
        auto* const health = session.Health();
        const auto* person = health ? health->Find(self.body.id) : nullptr;
        if (person && person->key == self.body && (person->suspended || person->health.down()))
            return Result::Down;
        if (!InReach())
            return Result::TooFar;
        switch (action.kind) {
            case Kind::Dig:
            case Kind::Fill: {
                const auto edited = EditGround(action.kind == Kind::Fill);
                if (edited == Result::Done)
                    UseGroundTool(action.kind == Kind::Fill ? "fill" : "dig");
                return edited;
            }
            case Kind::Plant:
                return Plant();
            case Kind::Water:
            case Kind::Fertilize:
            case Kind::Harvest:
                return Tend();
            case Kind::PickUp:
                return PickUp();
            case Kind::Throw:
                return Throw();
            case Kind::Equip:
                return Equip();
            case Kind::Eat:
                return Eat();
            case Kind::Strike:
                break; // a swing is body input, see game/LiveCombat.h
            case Kind::TendFire:
                return TendFire();
            case Kind::OpenContainer:
                return UseContainer(ContainerAct::Open);
            case Kind::CloseContainer:
                return UseContainer(ContainerAct::Close);
            case Kind::TakeOut:
                return UseContainer(ContainerAct::Take);
            case Kind::PutIn:
                return UseContainer(ContainerAct::Store);
            case Kind::TakeToPack:
                return UseContainer(ContainerAct::TakeToPack);
            case Kind::PutFromPack:
                return UseContainer(ContainerAct::PutFromPack);
            case Kind::TakeAll:
                return UseContainer(ContainerAct::TakeAll);
            case Kind::StowInPack:
                return UsePack(PackAct::Stow);
            case Kind::HoldFromPack:
                return UsePack(PackAct::Hold);
            case Kind::ArrangePack:
                return UsePack(PackAct::Arrange);
            case Kind::EatFromPack:
                return UsePack(PackAct::Eat);
            case Kind::ChooseDeathCost:
                return ChooseDeathCost(health);
            case Kind::Watch:
                return Watch();
            case Kind::InstallCell:
            case Kind::EjectCell:
            case Kind::SwapCell:
            case Kind::SwapToolCells:
            case Kind::RepairCell:
            case Kind::CrankCell:
                // These only exist with a guard; a world that cannot do them says so.
                return guard ? SocketOperation() : Result::Unsupported;
            case Kind::MakeItem:
                return UseWork(PackAct::Make);
            case Kind::RepairItem:
                return UseWork(PackAct::Repair);
        }
        return Result::Unsupported;
    }
};
} // namespace

std::shared_ptr<const SessionSeeds>
MakeSessionSeeds(const std::vector<luminumbra::foliage::SpeciesTemplate>& species) {
    return std::make_shared<const SessionSeeds>(species, SpeciesDigest(species));
}

std::shared_ptr<const SessionSeeds> LoadSessionSeeds(const std::filesystem::path& directory) {
    luminumbra::foliage::SpeciesRegistry species;
    std::vector<std::string> errors;
    species.LoadFromDirectory(directory, errors);
    for (const auto& error : errors)
        LUMINUMBRA_CORE_WARN("Session species: {}", error);
    return MakeSessionSeeds(species.all());
}

SessionActions::SessionActions()
    : m_seeds(MakeSessionSeeds({})) {}

void SessionActions::SetRaces(std::shared_ptr<const luminumbra::game::RaceBodies> races) {
    m_races = std::move(races);
}

float SessionActions::EyeHeight(std::string_view character) const {
    // Whole millimetres of the data table, so every machine reaches from the same point.
    return m_races && m_races->Has(character)
               ? static_cast<float>(m_races->Find(character).eye_height_mm) * 0.001f
               : kDefaultEyeHeight;
}

void SessionActions::SetSeeds(std::shared_ptr<const SessionSeeds> seeds) {
    m_seeds = seeds ? std::move(seeds) : MakeSessionSeeds({});
}

void SessionActions::Apply(GameSession& session,
                           std::span<const World::PlayerAvatar> avatars,
                           const World::SessionRoster& roster,
                           std::uint64_t player,
                           std::uint64_t tick,
                           const SessionAction& action,
                           const SessionGuard* guard) {
    const auto* self = roster.Find(player);
    if (!self || self->suspended || self->avatar >= avatars.size())
        return;
    auto& state = m_players[player];
    if (action.sequence <= state.last_sequence)
        return;
    state.last_sequence = action.sequence;
    state.last_kind = action.kind;
    if (tick < state.ready_tick) {
        state.last_result = Result::TooSoon;
        return;
    }
    // A refused action takes its time too, so asking again and again cannot load the host.
    state.ready_tick = tick + kActionTicks;
    const Vec3 aim(static_cast<float>(action.aim_mm[0]) * 0.001f,
                   static_cast<float>(action.aim_mm[1]) * 0.001f,
                   static_cast<float>(action.aim_mm[2]) * 0.001f);
    SessionDeed deed{.tick = tick,
                     .player = player,
                     .kind = action.kind,
                     .at_mm = action.aim_mm,
                     .subject = action.subject};
    const auto spends = session.m_handSpends.size();
    const bool at_limit =
        action.kind == Kind::PickUp && AcquisitionRoom(session) <= session.m_handGifts.size();
    state.last_result =
        Actor{session,
              avatars,
              roster,
              *self,
              tick,
              action,
              aim,
              state,
              m_seeds->species,
              deed,
              at_limit ? this : nullptr,
              m_races && m_races->Has(self->character) ? &m_races->Find(self->character) : nullptr,
              guard}
            .Run();
    if (state.last_result != Result::Done) {
        return;
    }
    const auto* boxes = session.PlacedContainers();
    if (session.m_handSpends.size() != spends ||
        (action.kind == Kind::PutFromPack && boxes &&
         boxes->PackDepositResult(self->body).has_value())) {
        // A reservation is invisible until its destination accepts it.
        state.last_result = Result::Unavailable;
        m_pending.push_back({deed, action.sequence, m_deeds.size(), self->body});
    } else {
        m_deeds.push_back(deed);
    }
}

void SessionActions::Settle(const luminumbra::game::CombatReport& committed,
                            const WorldContainers* boxes) {
    std::size_t added = 0;
    for (const auto& pending : m_pending) {
        if (pending.deed.kind == Kind::PutFromPack) {
            if (!boxes || !boxes->PackDepositResult(pending.owner).value_or(false)) {
                continue;
            }
        } else if (std::ranges::find(committed.spent, pending.owner,
                                     &luminumbra::game::CombatSpent::owner) ==
                   committed.spent.end()) {
            continue;
        }
        const auto player = m_players.find(pending.deed.player);
        if (player == m_players.end()) {
            continue;
        }
        if (player->second.last_sequence == pending.sequence) {
            player->second.last_result = Result::Done;
        }
        const auto at = static_cast<std::ptrdiff_t>(pending.before + added);
        m_deeds.insert(m_deeds.begin() + at, pending.deed);
        ++added;
    }
    m_pending.clear();
}

void SessionActions::Begin() {
    m_pending.clear();
    m_deeds.clear();
}

bool SessionActions::HasItems() const {
    return !CheckItems([](const GroundObject&) { return false; });
}

std::size_t SessionActions::AcquisitionRoom(const GameSession& session) const {
    std::size_t used = m_waiting.size();
    for (const auto& [id, player] : m_players) {
        for (const auto& slot : player.items) {
            used += slot.has_value();
        }
    }
    for (const auto& grip : session.BodyCustody()) {
        used += grip.retained.has_value();
    }
    return used < kMaxOutstanding ? kMaxOutstanding - used : 0;
}

bool SessionActions::OwnersFit(const World::SessionRoster& roster) const {
    return std::ranges::all_of(
        m_players, [&](const auto& entry) { return roster.Find(entry.first) != nullptr; });
}

bool SessionActions::ItemsFit(const GameSession& session) const {
    const auto cursor = session.GetActiveRegionLedger().next_persistent_id();
    const auto tick = session.GetSimulationTickCount();
    std::set<std::uint64_t> retained;
    // Every tool and cell serial of every owner. One serial in two places is one item copied.
    std::set<std::uint64_t> serials;
    const auto fits = [&](const GroundObject& item) {
        return item.id < cursor && retained.insert(item.id).second &&
               GameSession::ValidItemAt(item, session.Items(), tick) &&
               !session.GetGroundObjects().find(item.id) &&
               Containers::ClaimSerials(item.state, cursor, tick, serials);
    };
    if (!CheckItems(fits)) {
        return false;
    }
    for (const auto& held : session.BodyCustody()) {
        if (held.retained && !fits(*held.retained)) {
            return false;
        }
    }
    if (retained.size() > kMaxOutstanding) {
        return false;
    }
    if (const auto* thrown = session.Thrown()) {
        for (const auto& flight : thrown->items()) {
            if (!fits(flight.item)) {
                return false;
            }
        }
    }
    for (const auto& [id, object] : session.GetGroundObjects().objects()) {
        if (!Containers::ClaimSerials(object.state, cursor, tick, serials)) {
            return false;
        }
    }
    if (const auto* packs = session.Packs(); packs && !packs->ClaimSerials(cursor, tick, serials)) {
        return false;
    }
    using Identity = Components::SimulationIdentityComponent;
    const auto& registry = session.GetRegistry();
    for (const auto entity : registry.view<const Containers::ContainerComponent>()) {
        const auto& container = registry.get<const Containers::ContainerComponent>(entity);
        const auto rules = session.Items() ? session.Items()->Containers() : nullptr;
        if (container.charge_since_tick > tick ||
            (container.charge_since_tick != 0 &&
             !(rules && rules->chargers.contains(container.definition_id))) ||
            !Containers::ClaimSerials(container.store, cursor, tick, serials)) {
            return false;
        }
    }
    if (retained.empty() && serials.empty()) {
        return true;
    }
    if (std::ranges::any_of(serials,
                            [&](std::uint64_t serial) { return retained.contains(serial); })) {
        return false;
    }
    const auto identities = registry.view<const Identity>();
    for (const auto entity : identities) {
        const auto id = identities.get<const Identity>(entity).id;
        // A serial is drawn from the identity space, so it can never equal an entity.
        if (retained.contains(id) || serials.contains(id)) {
            return false;
        }
    }
    return true;
}

bool SessionActions::CheckItems(const std::function<bool(const GroundObject&)>& fits) const {
    if (!std::ranges::all_of(m_waiting, fits)) {
        return false;
    }
    return std::ranges::all_of(m_players, [&](const auto& entry) {
        return std::ranges::all_of(entry.second.items,
                                   [&](const auto& item) { return !item || fits(*item); });
    });
}

void SessionActions::AppendItems(std::string& bytes) const {
    for (const auto& [id, player] : m_players) {
        for (std::size_t slot = 0; slot < player.items.size(); ++slot) {
            if (const auto& item = player.items[slot]) {
                bytes.push_back('V');
                Put(bytes, id);
                Put(bytes, static_cast<std::uint8_t>(slot));
                Put(bytes, player.in_hand);
                PutItem(bytes, *item);
            }
        }
    }
    for (const auto& item : m_waiting) {
        bytes.push_back('D');
        PutItem(bytes, item);
    }
}

std::optional<GroundObject> SessionActions::TakeWaitingDrop(std::uint64_t id) {
    const auto drop = std::ranges::find(m_waiting, id, &GroundObject::id);
    if (drop == m_waiting.end())
        return std::nullopt;
    const auto item = *drop;
    m_waiting.erase(drop);
    return item;
}

void SessionActions::RetryDrops(GameSession& session) {
    // The queue itself records the next turn across checkpoints and restarts.
    const auto attempts = (std::min)(m_waiting.size(), kRetriesPerTick);
    for (std::size_t i = 0; i < attempts; ++i) {
        if (!session.ReturnGroundObject(m_waiting.front())) {
            m_waiting.push_back(m_waiting.front());
        }
        m_waiting.pop_front();
    }
}

void SessionActions::QueueDrop(GroundObject item, const Vec3& position) {
    if (const auto aim = SessionActionAim(position)) {
        item.x_mm = aim->at(0);
        item.y_mm = aim->at(1);
        item.z_mm = aim->at(2);
    }
    m_waiting.push_back(item);
}

void SessionActions::Depart(GameSession& session,
                            const World::SessionRoster::Entry& entry,
                            const Vec3& position,
                            const GroundObject* grip,
                            bool lose) {
    auto* packs = session.Packs();
    const auto dispose = [&](const GroundObject& item) {
        if (lose) {
            return;
        }
        if ((entry.suspended || entry.epoch == 0) && packs && packs->Collect(entry.body.id, item)) {
            return;
        }
        QueueDrop(item, position);
        if (session.GroundAcceptsAnyObject() && session.ReturnGroundObject(m_waiting.back())) {
            m_waiting.pop_back();
        }
    };
    if (grip) {
        dispose(*grip);
    }
    if (const auto found = m_players.find(entry.player); found != m_players.end()) {
        for (const auto& item : found->second.items) {
            if (item) {
                dispose(*item);
            }
        }
        m_players.erase(found);
    }
    if (auto* props = session.Props()) {
        props->Drop(entry.body.id);
    }
    if (packs) {
        if (lose) {
            (void)packs->Set(entry.body.id, Containers::MakeStore(BodyPacks::kPlaces, 0, 0));
        } else {
            packs->PutDown(entry.body.id, position);
        }
    }
}

void SessionActions::LayDown(GameSession& session,
                             std::uint64_t player,
                             const Vec3& at,
                             bool lose) {
    const auto found = m_players.find(player);
    const auto place = SessionActionAim(at);
    if (found == m_players.end() || !place)
        return;
    for (auto& item : found->second.items) {
        if (!item)
            continue;
        auto object = *item;
        object.x_mm = (*place)[0];
        object.y_mm = (*place)[1];
        object.z_mm = (*place)[2];
        if (lose || session.ReturnGroundObject(object))
            item.reset();
    }
}

const SessionActions::Player* SessionActions::Find(std::uint64_t player) const {
    const auto found = m_players.find(player);
    return found == m_players.end() ? nullptr : &found->second;
}

void SessionActions::Capture(std::string& bytes) const {
    bytes.clear();
    Put(bytes, m_seeds->digest);
    Put(bytes, static_cast<std::uint32_t>(m_players.size()));
    for (const auto& [id, player] : m_players) {
        Put(bytes, id);
        Put(bytes, player.last_sequence);
        Put(bytes, static_cast<std::uint8_t>(player.last_kind));
        Put(bytes, static_cast<std::uint8_t>(player.last_result));
        Put(bytes, player.ready_tick);
        Put(bytes, player.seeds);
        Put(bytes, player.harvests);
        Put(bytes, player.in_hand);
        // One spare byte keeps the fixed part at 28.
        Put(bytes, std::uint8_t{0});
        for (const auto& item : player.items) {
            Put(bytes, static_cast<std::uint8_t>(item.has_value()));
            PutItem(bytes, item.value_or(GroundObject{}));
        }
    }
    for (const auto& item : m_waiting) {
        PutItem(bytes, item);
    }
}

bool SessionActions::Restore(std::string_view bytes) {
    std::size_t at = 0;
    return bytes.size() >= 12 && Get<std::uint64_t>(bytes, at) == m_seeds->digest &&
           RestoreSaved(bytes);
}

bool SessionActions::UpgradeSaved(std::string& bytes) {
    if (bytes.size() < 12)
        return false;
    std::size_t at = 8;
    const auto count = Get<std::uint32_t>(bytes, at);
    if (count > Net::kMaxSessionPlayers)
        return false;
    const auto base = 12 + count * kPreviousPlayerBytes;
    if (bytes.size() < base || (bytes.size() - base) % kPreviousItemBytes != 0 ||
        (bytes.size() - base) / kPreviousItemBytes > kMaxOutstanding) {
        return false;
    }
    // An old item and a new one with no serial and no cell differ only by the zeros that follow
    // the condition and the made tick, which close every item record.
    constexpr auto kExtension =
        Containers::ItemState::kBytes - Containers::ItemState::kPreviousBytes;
    const std::string zeros(kExtension, '\0');
    std::string upgraded(bytes, 0, 12);
    const auto item = [&](std::size_t from) {
        upgraded.append(bytes, from, kPreviousItemBytes);
        upgraded += zeros;
    };
    at = 12;
    for (std::uint32_t i = 0; i < count; ++i) {
        upgraded.append(bytes, at, 28);
        at += 28;
        for (std::size_t slot = 0; slot < kSessionCarriedItems; ++slot) {
            upgraded.push_back(bytes[at++]);
            item(at);
            at += kPreviousItemBytes;
        }
    }
    for (; at < bytes.size(); at += kPreviousItemBytes)
        item(at);
    bytes = std::move(upgraded);
    return true;
}

bool SessionActions::RestoreSaved(std::string_view bytes) {
    if (bytes.size() < 12)
        return false;
    std::size_t at = 8;
    const auto count = Get<std::uint32_t>(bytes, at);
    const auto base = 12 + count * kPlayerBytes;
    if (count > Net::kMaxSessionPlayers || bytes.size() < base ||
        (bytes.size() - base) % kItemBytes != 0 ||
        (bytes.size() - base) / kItemBytes > kMaxOutstanding) {
        return false;
    }
    std::map<std::uint64_t, Player> players;
    std::vector<std::uint64_t> items;
    // One serial, one place: a cell or tool named twice would be a copy.
    std::vector<std::uint64_t> serials;
    const auto note = [&](const GroundObject& item) {
        for (const auto serial : {item.state.tool_serial, item.state.cell.serial}) {
            if (serial != 0)
                serials.push_back(serial);
        }
    };
    std::uint64_t previous = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto id = Get<std::uint64_t>(bytes, at);
        Player player;
        player.last_sequence = Get<std::uint32_t>(bytes, at);
        const auto kind = Get<std::uint8_t>(bytes, at);
        const auto result = Get<std::uint8_t>(bytes, at);
        player.ready_tick = Get<std::uint64_t>(bytes, at);
        player.seeds = Get<std::uint16_t>(bytes, at);
        player.harvests = Get<std::uint16_t>(bytes, at);
        player.in_hand = Get<std::uint8_t>(bytes, at);
        if (id <= previous || player.last_sequence == 0 || !KnownSessionAction(kind) ||
            !KnownSessionResult(result) || player.seeds > kMaxCount ||
            player.harvests > kMaxCount || player.in_hand >= kSessionCarriedItems ||
            Get<std::uint8_t>(bytes, at) != 0)
            return false;
        previous = id;
        player.last_kind = static_cast<Kind>(kind);
        player.last_result = static_cast<Result>(result);
        for (auto& slot : player.items) {
            const auto present = Get<std::uint8_t>(bytes, at);
            const auto item = GetItem(bytes, at);
            if (present > 1 || (present == 0 && item != GroundObject{}) ||
                (present == 1 && !GroundObjectStore::valid(item)))
                return false;
            if (present == 0)
                continue;
            items.push_back(item.id);
            note(item);
            slot = item;
        }
        players.emplace(id, player);
    }
    std::deque<GroundObject> waiting;
    while (at < bytes.size()) {
        const auto item = GetItem(bytes, at);
        if (!GroundObjectStore::valid(item)) {
            return false;
        }
        items.push_back(item.id);
        note(item);
        waiting.push_back(item);
    }
    std::ranges::sort(items);
    std::ranges::sort(serials);
    if (items.size() > kMaxOutstanding || std::ranges::adjacent_find(items) != items.end() ||
        std::ranges::adjacent_find(serials) != serials.end()) {
        return false;
    }
    m_pending.clear();
    m_waiting = std::move(waiting);
    m_players = std::move(players);
    m_deeds.clear();
    return true;
}

} // namespace Luminumbra::world
