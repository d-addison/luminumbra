#include "BodyPacks.h"

#include "../containers/ContainerOps.h"
#include "../game/GroundObjectBytes.h"
#include "../game/ItemCatalogue.h"
#include "../game/MakingTable.h"
#include "../game/PackMaking.h"
#include "GameSession.h"
#include "Hearths.h"
#include "LooseProps.h"
#include "WorldContainers.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <optional>
#include <utility>

namespace Luminumbra::world {
namespace {

namespace body = luminumbra::body;
using Containers::ItemStack;
using Containers::ItemStore;
using Result = SessionActionResult;

constexpr std::array<const char*, 6> kActNames{"stow", "hold", "arrange", "eat", "make", "repair"};
constexpr std::uint32_t kPlaceMask = 15;
constexpr std::uint32_t kTagMask = (1u << 14) - 1;
// A count and name length, followed by the name and item state of each place.
constexpr std::size_t kPlaceBytes = 4 + 1;
constexpr std::size_t kMaxNameBytes = 64;
// A count that cannot start a stack distinguishes an unplaced pack. Carried packs
// keep their original representation. The queue order survives reuse of a body id.
constexpr auto kUnplaced = std::numeric_limits<std::uint32_t>::max();
using Feet = std::array<std::int64_t, 3>;
constexpr std::size_t kDestinationBytes = 3 * sizeof(std::int64_t);
constexpr std::size_t kMaxRecordBytes =
    sizeof(kUnplaced) + kDestinationBytes +
    BodyPacks::kPlaces * (kPlaceBytes + kMaxNameBytes + Containers::ItemState::kBytes);

ItemStore EmptyPack() {
    constexpr auto kAny = std::uint64_t{std::numeric_limits<std::uint32_t>::max()} << 16;
    return Containers::MakeStore(BodyPacks::kPlaces, kAny, kAny);
}

std::string Encode(const ItemStore& store) {
    std::string bytes;
    for (const auto& stack : store.slots) {
        SessionBytes::Put(bytes, stack.count);
        SessionBytes::Put(bytes, static_cast<std::uint8_t>(stack.item_id.size()));
        bytes += stack.item_id;
        SessionBytes::PutState(bytes, stack.state);
    }
    return bytes;
}

// Refuses every record that a running world could not have written. Which items exist and how
// many share a place is part of the content digest of the module.
const char* Decode(const ComponentRecord& record, ItemStore& store, std::optional<Feet>& feet) {
    if (record.entity == 0)
        return "body id out of range";
    store = EmptyPack();
    const std::string_view bytes = record.bytes;
    std::size_t at = 0;
    if (bytes.size() >= sizeof(kUnplaced) &&
        SessionBytes::Get<std::uint32_t>(bytes, at) == kUnplaced) {
        if (bytes.size() - at < kDestinationBytes) {
            return "missing pack destination";
        }
        for (auto& axis : feet.emplace()) {
            axis = std::bit_cast<std::int64_t>(SessionBytes::Get<std::uint64_t>(bytes, at));
            if (axis < -WorldContainers::kMaxCoordinateMm ||
                axis > WorldContainers::kMaxCoordinateMm) {
                return "pack destination out of range";
            }
        }
    } else {
        at = 0;
    }
    bool any = false;
    for (auto& stack : store.slots) {
        if (bytes.size() - at < kPlaceBytes)
            return "pack record ends early";
        stack.count = SessionBytes::Get<std::uint32_t>(bytes, at);
        const auto length = SessionBytes::Get<std::uint8_t>(bytes, at);
        if (length > kMaxNameBytes || bytes.size() - at < length + Containers::ItemState::kBytes) {
            return "pack record ends early";
        }
        stack.item_id = std::string(bytes.substr(at, length));
        at += length;
        stack.state = SessionBytes::GetState(bytes, at);
        if (!stack.ValidState()) {
            return "invalid item state in a pack";
        }
        if (stack.empty() != (length == 0) ||
            (length != 0 && !Containers::IsValidId(stack.item_id))) {
            return "impossible item in a pack";
        }
        any = any || length != 0;
    }
    if (at != bytes.size())
        return "pack record is too long";
    return any ? nullptr : "record of an empty pack";
}

std::int64_t Millimetres(float metres) {
    // Exact in double for every float, and rounded without the rounding mode.
    return static_cast<std::int64_t>(std::floor(static_cast<double>(metres) * 1000.0 + 0.5));
}

std::optional<Feet> PackDestination(const Vec3& position) {
    constexpr double kLimit = WorldContainers::kMaxCoordinateMm / 1000.0;
    for (const auto axis : {position.x, position.y, position.z}) {
        if (!std::isfinite(axis) || std::abs(axis) > kLimit) {
            return std::nullopt;
        }
    }
    return Feet{Millimetres(position.x), Millimetres(position.y), Millimetres(position.z)};
}

std::optional<std::array<std::int64_t, 3>> FeetOf(const GameSession& session,
                                                  const body::BodyKey& key) {
    const auto motion = session.BodyParticipantMotion(key);
    if (!motion)
        return std::nullopt;
    const auto& at = motion->position;
    return std::array{Millimetres(at.x), Millimetres(at.y), Millimetres(at.z)};
}

Containers::OpContext Context(const luminumbra::game::ItemCatalogue& items) {
    static const Containers::ContainerDefinitionTable kNoContainers;
    return {items.ContainerTraits(), kNoContainers};
}

bool FitsPack(const ItemStore& store,
              const Containers::ItemTraitsTable* items,
              std::uint64_t tick) {
    return std::ranges::all_of(store.slots, [&](const ItemStack& stack) {
        if (stack.empty()) {
            return stack == ItemStack{};
        }
        if (!stack.ValidState() || stack.state.made_tick > tick) {
            return false;
        }
        if (!items) {
            return Containers::IsValidId(stack.item_id);
        }
        const auto* traits = items->Find(stack.item_id);
        return traits && stack.count <= traits->max_stack && stack.state.Fits(traits->state_kind);
    });
}

} // namespace

std::uint32_t PackSubject(const PackRequest& request) {
    return (request.slot & kPlaceMask) | (request.to & kPlaceMask) << 4 |
           (request.item & kTagMask) << 8;
}

PackRequest PackRequestOf(PackAct act, std::uint32_t subject) {
    return {act, subject & kPlaceMask, (subject >> 4) & kPlaceMask, subject >> 8};
}

std::string PackCommand(const PackRequest& request) {
    return "pack.use " + std::string(kActNames.at(static_cast<std::size_t>(request.act))) + ' ' +
           std::to_string(request.slot) + ' ' + std::to_string(request.to) + ' ' +
           std::to_string(request.item);
}

std::string_view PackRefusalText(Result result) {
    switch (result) {
        case Result::Done:
            return "";
        case Result::NothingThere:
            return "It is no longer there";
        case Result::HandsFull:
            return "Your hands are full";
        case Result::NothingHeld:
            return "There is nothing in your hand";
        case Result::NoRoom:
            return "Your pack is full";
        case Result::NotAccepted:
            return "That does not go into your pack";
        case Result::NotFood:
            return "You cannot eat that";
        case Result::Spoiled:
            return "That food has spoiled";
        case Result::NotHungry:
            return "You are not hungry";
        case Result::Missing:
            return "You do not carry what that needs";
        case Result::NeedsTool:
            return "You need a tool for that";
        case Result::NeedsFire:
            return "That is made at a fire";
        case Result::Whole:
            return "That needs no repair";
        case Result::TooSoon:
            return "You are still busy";
        default:
            return "That does not work here";
    }
}

bool BodyPacks::Register(GameSession& session, std::string& error) {
    if (session.Items()) {
        m_traits = session.Items()->ContainerTraits();
    }
    auto module = Module();
    module.content_digest = session.Items() ? session.Items()->Digest() : 0;
    const auto result = session.RegisterModule(kModule, std::move(module));
    if (result != SessionModuleResult::Ok)
        error = "The packs could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

ItemStore BodyPacks::Of(std::uint64_t body) const {
    const auto found = std::ranges::lower_bound(m_packs, body, {}, &BodyPack::body);
    return found == m_packs.end() || found->body != body ? EmptyPack() : found->store;
}

bool BodyPacks::Set(std::uint64_t body, const ItemStore& store) {
    const auto tick = m_session ? m_session->GetSimulationTickCount() : WorldClock::kTickLimit;
    if (body == 0 || store.slots.size() != kPlaces ||
        !FitsPack(store, m_traits ? &*m_traits : nullptr, tick)) {
        return false;
    }
    const auto found = std::ranges::lower_bound(m_packs, body, {}, &BodyPack::body);
    const bool known = found != m_packs.end() && found->body == body;
    if (std::ranges::all_of(store.slots, &ItemStack::empty)) {
        if (known)
            m_packs.erase(found);
        return true;
    }
    if (known)
        found->store = store;
    else if (m_packs.size() + m_pending.size() < kMaxPacks)
        m_packs.insert(found, {body, store});
    else
        return false;
    return true;
}

Result BodyPacks::Use(const body::BodyKey& key,
                      const PackRequest& request,
                      std::optional<std::uint64_t> tick) {
    const auto* items = m_session ? m_session->Items() : nullptr;
    if (!items) {
        return Result::Unsupported;
    }
    if (request.act == PackAct::Stow) {
        return Stow(key);
    }
    if (request.act == PackAct::Make || request.act == PackAct::Repair) {
        return Work(key, request, tick.value_or(m_session->GetSimulationTickCount()));
    }
    if (request.slot >= kPlaces || request.to >= kPlaces) {
        return Result::Unsupported;
    }
    const auto found = std::ranges::lower_bound(m_packs, key.id, {}, &BodyPack::body);
    if (found == m_packs.end() || found->body != key.id) {
        return Result::NothingThere;
    }
    auto& stack = found->store.slots.at(request.slot);
    if (stack.empty() || ContainerItemTag(stack.item_id) != request.item) {
        return Result::NothingThere;
    }
    // Validate the entire source first. Once the destination accepts, removing one unit
    // in place cannot fail, even when this was the last occupied slot.
    const auto at = tick.value_or(m_session->GetSimulationTickCount());
    if (!FitsPack(found->store, &items->ContainerTraits(), at)) {
        return Result::Unavailable;
    }
    if (request.act == PackAct::Arrange) {
        auto& other = found->store.slots.at(request.to);
        const auto* traits = items->ContainerTraits().Find(stack.item_id);
        if (request.to == request.slot || !traits) {
            return Result::Unsupported;
        }
        if (other.item_id != stack.item_id) {
            std::swap(stack, other);
        } else {
            const auto room = traits->max_stack - (std::min)(other.count, traits->max_stack);
            const auto moved = (std::min)(room, stack.count);
            if (moved == 0) {
                return Result::NoRoom;
            }
            other.Merge(moved, stack.state);
            stack.Remove(moved);
        }
        return Result::Done;
    }
    const auto* item = items->FindByContainerId(stack.item_id);
    if (!item) {
        return Result::NotAccepted;
    }
    const auto result = request.act == PackAct::Hold
                            ? Hold(key, stack)
                            : m_session->EatItem(key, item->type, stack.state, at);
    if (result == Result::Done) {
        stack.Remove(1);
        if (std::ranges::all_of(found->store.slots, &ItemStack::empty)) {
            m_packs.erase(found);
        }
    }
    return result;
}

namespace {
// Whether a fire that makes heat burns within reach of these feet.
bool FireNear(std::span<const Hearth> fires, const Feet& feet) {
    constexpr std::int64_t kReachMm = static_cast<std::int64_t>(kSessionFireReach * 1000.0f);
    return std::ranges::any_of(fires, [&](const Hearth& fire) {
        const auto state = Hearths::Rules().StateOf(fire.bed);
        if (state != Components::FuelBedState::Burning && state != Components::FuelBedState::Embers)
            return false;
        std::int64_t squared = 0;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const auto delta = feet[axis] - fire.position_mm[axis];
            squared += delta * delta;
        }
        return squared <= kReachMm * kReachMm;
    });
}
} // namespace

Result BodyPacks::Work(const body::BodyKey& key, const PackRequest& request, std::uint64_t tick) {
    const auto* items = m_session->Items();
    const auto* table = items->Making().get();
    if (!table) {
        return Result::Unsupported;
    }
    // The pack is copied, changed whole and put back, so a refusal leaves it as it was.
    // Food made now is dated no later than the world clock, which the pack check demands.
    auto store = Of(key.id);
    const auto dated = (std::min)(tick, m_session->GetSimulationTickCount());
    if (!FitsPack(store, &items->ContainerTraits(), dated)) {
        return Result::Unavailable;
    }
    if (request.act == PackAct::Make) {
        const auto* recipe = table->Find(request.item);
        if (!recipe) {
            return Result::NothingThere;
        }
        bool fire = false;
        if (recipe->place == luminumbra::game::MakePlace::Fire) {
            const auto feet = FeetOf(*m_session, key);
            fire = feet && FireNear(m_session->PlacedHearths(), *feet);
        }
        switch (luminumbra::game::Make(*items, *recipe, fire, dated, store)) {
            case luminumbra::game::MakeRefusal::None:
                break;
            case luminumbra::game::MakeRefusal::Missing:
                return Result::Missing;
            case luminumbra::game::MakeRefusal::NeedsTool:
                return Result::NeedsTool;
            case luminumbra::game::MakeRefusal::NeedsFire:
                return Result::NeedsFire;
            case luminumbra::game::MakeRefusal::NoRoom:
                return Result::NoRoom;
        }
    } else {
        if (request.slot >= kPlaces) {
            return Result::Unsupported;
        }
        const auto& place = store.slots[request.slot];
        if (place.empty() || ContainerItemTag(place.item_id) != request.item) {
            return Result::NothingThere;
        }
        switch (luminumbra::game::Repair(*items, table->RepairGain(), request.slot, store)) {
            case luminumbra::game::RepairRefusal::None:
                break;
            case luminumbra::game::RepairRefusal::NothingThere:
                return Result::NothingThere;
            case luminumbra::game::RepairRefusal::NotATool:
                return Result::NotAccepted;
            case luminumbra::game::RepairRefusal::Whole:
                return Result::Whole;
            case luminumbra::game::RepairRefusal::Missing:
                return Result::Missing;
        }
    }
    return Set(key.id, store) ? Result::Done : Result::Unavailable;
}

std::uint32_t BodyPacks::WorkTicks(const PackRequest& request) const {
    const auto* table =
        m_session && m_session->Items() ? m_session->Items()->Making().get() : nullptr;
    if (!table) {
        return 0;
    }
    if (request.act == PackAct::Repair) {
        return table->RepairTicks();
    }
    const auto* recipe = table->Find(request.item);
    return request.act == PackAct::Make && recipe ? recipe->ticks : 0;
}

std::uint64_t BodyPacks::WorkEnd(const PackRequest& request, std::uint64_t tick) const {
    return tick + (std::max)(std::uint64_t{WorkTicks(request)}, kSessionActionTicks);
}

std::optional<std::uint32_t>
BodyPacks::WearTool(const body::BodyKey& key, std::string_view action, std::uint32_t hand_ticks) {
    const auto* items = m_session ? m_session->Items() : nullptr;
    const auto found = std::ranges::lower_bound(m_packs, key.id, {}, &BodyPack::body);
    if (!items || found == m_packs.end() || found->body != key.id) {
        return std::nullopt;
    }
    const auto place = luminumbra::game::FindTool(*items, found->store, action);
    if (!place) {
        return std::nullopt;
    }
    auto& tool = found->store.slots[*place];
    const auto ticks = luminumbra::game::WorkTicksWithTool(hand_ticks, tool.state.condition);
    tool.state =
        luminumbra::game::AfterUse(*items->FindByContainerId(tool.item_id), tool.state, true);
    return ticks;
}

Result BodyPacks::Stow(const body::BodyKey& key) {
    const auto* held = m_session->HeldItemOf(key);
    if (!held)
        return Result::NothingHeld;
    const auto* item = m_session->Items()->FindByType(held->type);
    // Stacks preserve condition and batch date but cannot hold arbitrary payloads.
    if (!item || held->payload != item->payload || item->payload != 0)
        return Result::NotAccepted;
    const auto pack = Of(key.id);
    if (Containers::RoomFor(Context(*m_session->Items()), pack, item->container_id, 1) == 0)
        return Result::NoRoom;
    const auto put = [this, key, name = item->container_id](const GroundObject& spent) {
        return Insert(key.id, name, spent);
    };
    return m_session->TransferHeldItem(key, put) ? Result::Done : Result::Unavailable;
}

bool BodyPacks::Insert(std::uint64_t body, const std::string& item, const GroundObject& spent) {
    auto pack = Of(body);
    return Containers::Insert(Context(*m_session->Items()), pack, item, 1, spent.state) ==
               Containers::Refusal::None &&
           Set(body, pack);
}

Result BodyPacks::Hold(const body::BodyKey& key, const ItemStack& stack) {
    const auto* props = m_session->Props();
    if (m_session->HeldItemOf(key) || (props && props->HeldBy(key.id)))
        return Result::HandsFull;
    const auto* item = m_session->Items()->FindByContainerId(stack.item_id);
    const auto feet = FeetOf(*m_session, key);
    if (!item || !feet)
        return Result::Unavailable;
    // First the thing itself: when the world has no place for it, the pack keeps it.
    const auto object = m_session->SpawnGroundObject(item->type,
                                                     feet->at(0),
                                                     feet->at(1),
                                                     feet->at(2),
                                                     item->despawn_after,
                                                     item->payload,
                                                     stack.state);
    if (object == 0)
        return Result::Unavailable;
    // A hand that something else fills in this step leaves it at the feet.
    static_cast<void>(m_session->GiveGroundItem(key, object));
    return Result::Done;
}

bool BodyPacks::Collect(std::uint64_t body, const GroundObject& held) {
    const auto* items = m_session ? m_session->Items() : nullptr;
    const auto* item = items ? items->FindByType(held.type) : nullptr;
    return item && held.payload == 0 && item->payload == 0 &&
           Insert(body, item->container_id, held);
}

void BodyPacks::PutDown(std::uint64_t body, const Vec3& position) {
    const auto found = std::ranges::lower_bound(m_packs, body, {}, &BodyPack::body);
    if (!m_session || found == m_packs.end() || found->body != body) {
        return;
    }
    // A body can travel beyond the container grid. Choose the recovery site once,
    // even if the pack must wait through a restart for a free container.
    auto destination = PackDestination(position);
    if (!destination) {
        destination = PackDestination(m_session->GetMetadata().spawnPoint);
    }
    const auto feet = destination.value_or(Feet{});
    auto* const boxes = m_session->PlacedContainers();
    if (!boxes || boxes->LeavePack(found->store, feet) == 0) {
        // Transfer the existing allocation, even at the pack limit.
        m_pending.push_back({std::move(found->store), feet});
    }
    m_packs.erase(found);
}

void BodyPacks::RetryPlacement() {
    auto* boxes = m_session ? m_session->PlacedContainers() : nullptr;
    if (!boxes || m_pending.empty() || boxes->All().size() >= WorldContainers::kMaxContainers) {
        return;
    }
    auto& next = m_pending.front();
    if (boxes->LeavePack(next.store, next.feet) == 0) {
        m_pending.push_back(std::move(next));
    }
    m_pending.pop_front();
}

bool BodyPacks::Admit(const ComponentRecord& record,
                      const Containers::ItemTraitsTable* items,
                      std::uint64_t tick,
                      std::string& reason) {
    ItemStore store;
    std::optional<Feet> feet;
    if (const char* refusal = Decode(record, store, feet)) {
        reason = refusal;
        return false;
    }
    if (!FitsPack(store, items, tick)) {
        reason = "pack contents disagree with the world clock or catalogue";
        return false;
    }
    return true;
}

ComponentCodec BodyPacks::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes = kMaxPacks * (kMaxRecordBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        const auto& own = *static_cast<const BodyPacks*>(state);
        for (const auto& pack : own.m_packs) {
            out.push_back({pack.body, Encode(pack.store)});
        }
        // Pending records have no owner. Use the free record numbers in queue order.
        std::uint64_t number = 1;
        for (const auto& pending : own.m_pending) {
            while (std::ranges::binary_search(own.m_packs, number, {}, &BodyPack::body)) {
                ++number;
            }
            std::string bytes;
            SessionBytes::Put(bytes, kUnplaced);
            for (const auto axis : pending.feet) {
                SessionBytes::Put(bytes, std::bit_cast<std::uint64_t>(axis));
            }
            bytes += Encode(pending.store);
            out.push_back({number++, std::move(bytes)});
        }
        return true;
    };
    codec.validate_with_state =
        [](const void* state, std::span<const ComponentRecord> records, std::string& reason) {
            const auto& traits = static_cast<const BodyPacks*>(state)->m_traits;
            if (records.size() > kMaxPacks) {
                reason = "too many packs";
                return false;
            }
            return std::ranges::all_of(records, [&](const auto& record) {
                return Admit(record, traits ? &*traits : nullptr, WorldClock::kTickLimit, reason);
            });
        };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<BodyPacks*>(state);
            own.m_packs.clear();
            own.m_pending.clear();
            for (const auto& record : records) {
                BodyPack pack{.body = record.entity, .store = {}};
                std::optional<Feet> feet;
                if (Decode(record, pack.store, feet) != nullptr) {
                    continue;
                }
                if (feet) {
                    own.m_pending.push_back({std::move(pack.store), *feet});
                } else {
                    own.m_packs.push_back(std::move(pack));
                }
            }
            std::ranges::sort(own.m_packs, {}, &BodyPack::body);
        };
    return codec;
}

SessionModule BodyPacks::Module() {
    SessionModule module;
    module.state = this;
    module.components = {Codec()};
    module.start = [](void* state, GameSession& session, ModuleRegistry&) noexcept {
        static_cast<BodyPacks*>(state)->m_session = &session;
        return true;
    };
    module.stop = [](void* state, GameSession&) noexcept {
        auto& own = *static_cast<BodyPacks*>(state);
        own.m_session = nullptr;
        own.m_busy_until.clear();
    };
    // The component holds all state, and a checkpoint already carries that.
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
    use.name = "pack.use";
    use.description = "Stow the held item, or hold, move or eat what is in a place of the pack";
    const auto number = [](const char* name, float maximum) {
        return Commands::Argument{.name = name,
                                  .type = Commands::ArgumentType::Float,
                                  .minimum = 0.0f,
                                  .maximum = maximum};
    };
    use.arguments = {{.name = "act",
                      .type = Commands::ArgumentType::Enum,
                      .choices = {kActNames.begin(), kActNames.end()}},
                     number("slot", static_cast<float>(kPlaces - 1)),
                     number("to", static_cast<float>(kPlaces - 1)),
                     number("item", static_cast<float>(kTagMask))};
    use.authority = Commands::Authority::Authoritative;
    use.state = this;
    use.execute = [](void* state, const Commands::Invocation& call) -> Commands::Result {
        auto& own = *static_cast<BodyPacks*>(state);
        std::vector<body::BodyKey> people;
        if (own.m_session)
            for (const auto& participant : own.m_session->BodyParticipants())
                if (participant.key.kind == body::BodyKind::Avatar)
                    people.push_back(participant.key);
        if (people.size() != 1)
            return {Commands::Status::Unavailable, "This works only for a player alone in a world"};
        const auto whole = [&](std::size_t i) {
            return static_cast<std::uint32_t>(std::get<float>(call.arguments[i]));
        };
        const auto act = std::ranges::find(kActNames, std::get<std::string>(call.arguments[0]));
        const PackRequest request{static_cast<PackAct>(std::distance(kActNames.begin(), act)),
                                  whole(1),
                                  whole(2),
                                  whole(3)};
        // Making and mending keep a player busy as they do in a shared world (WorkEnd).
        const bool works = request.act == PackAct::Make || request.act == PackAct::Repair;
        const auto busy = own.m_busy_until.find(people.front().id);
        if (works && busy != own.m_busy_until.end() && call.tick < busy->second)
            return {Commands::Status::Failed, std::string(PackRefusalText(Result::TooSoon))};
        const auto result = own.Use(people.front(), request, call.tick);
        if (result != Result::Done)
            return {Commands::Status::Failed, std::string(PackRefusalText(result))};
        if (works)
            own.m_busy_until[people.front().id] = own.WorkEnd(request, call.tick);
        return {Commands::Status::Ok, "Pack"};
    };
    module.commands = {use};
    return module;
}

} // namespace Luminumbra::world
