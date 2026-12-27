#pragma once

// The containers that stand in a session's world: where each one is, who may reach into it,
// and what a player takes out or puts in.
//
// A session module. Each container is an entity with a ContainerComponent, which the save, the
// world hash and the join checkpoint already carry; this module saves where it stands. It puts
// one container beside every structure that game/ItemContainers.h names, once, when a player
// first comes near.
//
// A player moves one item at a time between a container and the hand (see LiveCombat.h), or
// whole places between it and the pack (see BodyPacks.h). Every
// world of a session decides that itself, in the order of the players, so of two players that
// reach for the same item one gets it.

#include "../body/BodyState.h"
#include "../body/CollisionView.h"
#include "../containers/ContainerOps.h"
#include "../game/ItemContainers.h"
#include "SessionModule.h"

#include <array>
#include <cstdint>
#include <glm/vec3.hpp>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Luminumbra::world {

struct PlacedContainer {
    std::uint32_t id = 0;       // 1..WorldContainers::kMaxContainers
    std::uint64_t identity = 0; // of the entity that holds the items
    // The structure that it belongs to. Without one, the place of the container itself.
    std::array<std::int32_t, 2> site{};
    std::array<std::int32_t, 3> position_mm{}; // the middle of its underside
    std::uint8_t quarter_turns = 0;            // about +Y

    [[nodiscard]] glm::vec3 Position() const;
    bool operator==(const PlacedContainer&) const = default;
};

enum class ContainerAct : std::uint8_t {
    Open,
    Close,
    Take,        // one item, into the hand
    Store,       // the held item
    TakeToPack,  // what is in the slot, as much of it as fits
    PutFromPack, // the same the other way; the slot is one of the pack
    TakeAll      // into the pack, whatever fits
};

enum class ContainerAnswer : std::uint8_t {
    Done,
    NothingThere, // no such container, or another item lies in the slot by now
    TooFar,
    NotOpen, // or its lid still moves
    NoRoom,
    Refused, // it does not take such an item
    HandsFull,
    NothingHeld,
    PackFull,
    Unavailable,
};
[[nodiscard]] std::string_view ContainerAnswerText(ContainerAnswer answer);

struct ContainerRequest {
    ContainerAct act = ContainerAct::Open;
    std::uint32_t id = 0;
    std::uint32_t slot = 0; // Take, TakeToPack, PutFromPack
    std::uint32_t item = 0; // with a slot: ContainerItemTag of what the player saw there
    bool operator==(const ContainerRequest&) const = default;
};

// 14 bits of the item's name, so that a request does not take what somebody else put there.
[[nodiscard]] std::uint32_t ContainerItemTag(std::string_view container_id);
// The 32-bit subject of a session action. The action's kind holds the act.
[[nodiscard]] std::uint32_t ContainerSubject(const ContainerRequest& request);
[[nodiscard]] ContainerRequest ContainerRequestOf(ContainerAct act, std::uint32_t subject);
// The authoritative command for a player alone in a world.
[[nodiscard]] std::string ContainerCommand(const ContainerRequest& request);

class WorldContainers {
public:
    static constexpr std::string_view kModule = "containers";
    static constexpr std::string_view kComponent = "engine.container_place";
    static constexpr std::uint32_t kComponentVersion = 1;
    static constexpr std::size_t kMaxContainers = 4095;
    static constexpr std::int32_t kMaxCoordinateMm = 2'000'000'000;
    // The part in containers.json that holds the pack of a player who left for good.
    static constexpr std::string_view kLeftPack = "dropped_pack";
    // How near a player comes before the container of a structure is put there.
    static constexpr int kPlacingRange = 48; // metres

    // Register before a world opens. This object must outlive the registration. Without
    // containers in the catalogue the world has none, and keeps the bytes it had.
    [[nodiscard]] bool Register(GameSession& session, std::string& error);

    // By ascending id.
    [[nodiscard]] std::span<const PlacedContainer> All() const {
        return m_placed;
    }
    [[nodiscard]] const PlacedContainer* Find(std::uint32_t id) const;
    // Null for an unknown one. Only until the registry changes.
    [[nodiscard]] const Containers::ContainerComponent*
    StateOf(const PlacedContainer& placed) const;
    [[nodiscard]] const luminumbra::game::ContainerBody*
    BodyOf(const PlacedContainer& placed) const;
    // The solid boxes, in metres, of the containers within `range` of `at` on the ground
    // plane. One pass over the placed list, resolving the state of near ones only.
    struct SolidBox {
        glm::vec3 low, high;
    };
    [[nodiscard]] std::vector<SolidBox> SolidBoxesNear(const glm::vec3& at, float range) const;
    // The nearest one that the body can reach.
    [[nodiscard]] const PlacedContainer* Within(const luminumbra::body::BodyKey& body) const;
    // Everything the body could do to it, with the reason where it cannot. The held item is
    // slot 0 of what the actor carries.
    [[nodiscard]] std::vector<Containers::ContextAction>
    Choices(const luminumbra::body::BodyKey& body, const PlacedContainer& placed) const;

    // Inside a tick, before the bodies step. What is taken lies at the feet until the hand
    // closes around it; what is stored leaves the hand in the same step.
    ContainerAnswer Use(const luminumbra::body::BodyKey& body, const ContainerRequest& request);

    // Puts an empty container down. Returns its id, or 0.
    std::uint32_t Place(std::string_view definition,
                        const std::array<std::int32_t, 3>& position_mm,
                        std::uint8_t quarter_turns,
                        std::optional<std::array<std::int32_t, 2>> site = std::nullopt);

    // Puts a pack down with everything in it, on the ground below. Whoever comes by can open it.
    // It is not solid, never decays, and goes once it is empty and closed. Returns its id, or 0
    // when the world cannot hold it, and then nothing changes.
    std::uint32_t LeavePack(const Containers::ItemStore& pack,
                            const std::array<std::int64_t, 3>& feet_mm);

    [[nodiscard]] bool HasReservations() const {
        return !m_reserved.empty();
    }
    void CancelReservation(const luminumbra::body::BodyKey& owner);
    // Resolve the pack deposits queued between this hand and the next one.
    void CommitPacksAfter(const luminumbra::body::BodyKey& owner);
    // Absent for an immediate action. A reserved deposit succeeds only at commit.
    [[nodiscard]] std::optional<bool>
    PackDepositResult(const luminumbra::body::BodyKey& owner) const;
    void ClearReservations() {
        m_reserved.clear();
    }

    // What happened since the last call, for ears and eyes.
    [[nodiscard]] std::vector<Containers::ContainerEvent> DrainEvents() {
        return m_events.Drain();
    }

private:
    [[nodiscard]] Containers::ContainerComponent* Mutable(const PlacedContainer& placed) const;
    [[nodiscard]] std::unordered_map<std::uint64_t, Containers::ContainerComponent*> States() const;
    [[nodiscard]] Containers::OpContext Context(Containers::ContainerEventStream* events) const;
    ContainerAnswer Take(const luminumbra::body::BodyKey& body,
                         const PlacedContainer& placed,
                         Containers::ContainerComponent& state,
                         Containers::Actor actor,
                         const ContainerRequest& request);
    ContainerAnswer Store(const luminumbra::body::BodyKey& body,
                          const PlacedContainer& placed,
                          Containers::ContainerComponent& state,
                          Containers::Actor actor);
    ContainerAnswer MoveWithPack(const luminumbra::body::BodyKey& body,
                                 const PlacedContainer& placed,
                                 Containers::ContainerComponent& state,
                                 Containers::Actor actor,
                                 const ContainerRequest& request);
    void Step(std::uint64_t tick);
    void PlaceNearPlayers();
    void RemoveEmptyPacks();
    void
    PublishSolids(const std::unordered_map<std::uint64_t, Containers::ContainerComponent*>& states);
    [[nodiscard]] bool Reserve(std::uint64_t identity, Containers::ItemStore& store) const;
    void SupplyFrame(const PlacedContainer& placed, Containers::ContainerComponent& state) const;
    ComponentCodec Codec();
    SessionModule Module();

    std::shared_ptr<const luminumbra::game::ItemContainers> m_catalogue;
    std::uint64_t m_digest = 0;
    GameSession* m_session = nullptr;
    std::vector<PlacedContainer> m_placed;
    // Sites that have no place for a container. Every world finds the same ones.
    std::set<std::array<std::int32_t, 2>> m_unfit;
    int m_unfitSeed = 0;
    std::vector<luminumbra::body::SolidKey> m_solids;
    Containers::ContainerEventStream m_events;
    struct PackDeposit {
        std::uint32_t id;
        std::uint32_t slot;
        Containers::Actor actor;
        bool committed = false;
    };
    struct Reservation {
        luminumbra::body::BodyKey owner;
        Containers::ItemStack item;
        std::optional<PackDeposit> pack = std::nullopt;
    };
    bool Deposit(std::uint64_t identity, const Reservation& request);
    std::unordered_map<std::uint64_t, std::vector<Reservation>> m_reserved;
    std::uint64_t m_tick = 0;
};

} // namespace Luminumbra::world
