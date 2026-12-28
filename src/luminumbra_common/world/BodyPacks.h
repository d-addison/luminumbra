#pragma once

// The pack of each player: twelve places beside the hand.
//
// A session module. It saves, hashes, checkpoints and replicates the pack of every body that
// carries something in it. Packs and containers use the same stacks and item state. The
// item catalogue says how many share one place. Weight has no limit here.
//
// Every world of a session moves the items itself, at the same tick and in the order of the
// players. A pack stays with its body for as long as the session keeps the player's place, so
// also through a lost connection, a save and a restarted host. When the body leaves for good,
// the whole pack stands where it was, as a container that anybody can open.

#include "../body/BodyState.h"
#include "../containers/ContainerTypes.h"
#include "SessionAction.h"
#include "SessionModule.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

enum class PackAct : std::uint8_t {
    Stow,    // what is in the hand
    Hold,    // one item from the place, into the empty hand
    Arrange, // the whole place onto another one: the same kind joins, another kind swaps
    Eat,     // one item from the place
    // Not about a place of the pack: what the pack holds is made into something, or mended.
    Make,   // item: the recipe of the making table, counted from 0 (game/MakingTable.h)
    Repair, // slot: the worn tool; item: ContainerItemTag of what the player saw there
};

struct PackRequest {
    PackAct act = PackAct::Stow;
    std::uint32_t slot = 0;
    std::uint32_t to = 0;   // Arrange
    std::uint32_t item = 0; // not Stow: ContainerItemTag of what the player saw in the place
    bool operator==(const PackRequest&) const = default;
};

// The 32-bit subject of a session action. The action's kind holds the act.
[[nodiscard]] std::uint32_t PackSubject(const PackRequest& request);
[[nodiscard]] PackRequest PackRequestOf(PackAct act, std::uint32_t subject);
// The authoritative command for a player alone in a world.
[[nodiscard]] std::string PackCommand(const PackRequest& request);
[[nodiscard]] std::string_view PackRefusalText(SessionActionResult result);

struct BodyPack {
    std::uint64_t body = 0;
    Containers::ItemStore store;
};

struct PendingPack {
    Containers::ItemStore store;
    std::array<std::int64_t, 3> feet;
};

class BodyPacks {
public:
    static constexpr std::size_t kPlaces = 12;
    static constexpr std::size_t kMaxPacks = 256;
    static constexpr std::string_view kModule = "body_packs";
    static constexpr std::string_view kComponent = "game.body_pack";
    // 3 stores the whole item state of each place (serial and cell). A saved world with
    // version 2 is read, with no cell anywhere, and written as 3.
    static constexpr std::uint32_t kComponentVersion = 3;
    static constexpr std::uint32_t kPreviousComponentVersion = 2;

    [[nodiscard]] SessionModule Module();
    // With `identities`, also claims the serials of the record's places in the world's shared
    // identity set (see Containers::ClaimSerials); `cursor` is the allocator's next identity.
    [[nodiscard]] static bool Admit(const ComponentRecord& record,
                                    const Containers::ItemTraitsTable* items,
                                    std::uint64_t tick,
                                    std::string& reason,
                                    std::uint64_t cursor = 0,
                                    std::set<std::uint64_t>* identities = nullptr);
    // Claims the serials of every pack, those waiting for a container included.
    [[nodiscard]] bool ClaimSerials(std::uint64_t cursor,
                                    std::uint64_t tick,
                                    std::set<std::uint64_t>& identities) const;
    // Register before a world opens. This object must outlive the registration.
    [[nodiscard]] bool Register(GameSession& session, std::string& error);

    // Those with something in them, ascending by body id.
    [[nodiscard]] std::span<const BodyPack> All() const {
        return m_packs;
    }
    // Owner-less departed packs waiting for a free container slot.
    [[nodiscard]] const std::deque<PendingPack>& Pending() const {
        return m_pending;
    }
    // A copy, empty for a body that carries nothing.
    [[nodiscard]] Containers::ItemStore Of(std::uint64_t body) const;
    // Replaces the pack. Refuses impossible stacks or too many packs without changing it.
    bool Set(std::uint64_t body, const Containers::ItemStore& store);

    // Inside a tick, before the bodies step. What goes into the hand lies at the feet until the
    // hand closes around it; what is stowed leaves the hand in the same step.
    // A guard (the kinds StowInPack, HoldFromPack, ArrangePack) names the exact held object or
    // the exact serial in the place. An item that is more than its kind is never moved without
    // one, and a guard that disagrees with what is there answers Stale and changes nothing.
    SessionActionResult Use(const luminumbra::body::BodyKey& body,
                            const PackRequest& request,
                            std::optional<std::uint64_t> tick = std::nullopt,
                            const SessionGuard* guard = nullptr);
    // The cell operations (InstallCell, EjectCell, SwapCell, SwapToolCells, RepairCell, CrankCell)
    // on the item in the hand and a place of this pack, decided in one place for solo and shared
    // worlds. All or nothing: the pack and the item in the hand change together, or neither does,
    // and no cell is made, lost or copied. Not for a hand that has a spend, a gift or a deposit
    // waiting (Contested). `tick` is the tick of the request.
    SessionActionResult Socket(const luminumbra::body::BodyKey& body,
                               SessionActionKind kind,
                               const SessionGuard& guard,
                               std::optional<std::uint64_t> tick = std::nullopt);
    // A departing owner can transfer an item directly to its pack. On refusal
    // the caller still owns the item and must place or queue it.
    // Ticks the player is busy after a Make or Repair that was answered Done.
    [[nodiscard]] std::uint32_t WorkTicks(const PackRequest& request) const;
    // The tick a player is free again after a Make or Repair that was answered Done at `tick`:
    // the table's time, and never less than the pause of any action. SessionActions keeps it as the
    // player's ready tick, which is saved and hashed with the players. A player alone in a world
    // has no such state, so alone play makes and mends without a pause.
    [[nodiscard]] std::uint64_t WorkEnd(const PackRequest& request, std::uint64_t tick) const;
    // A job of the hands that a tool of this action in the pack does faster: the tool in the best
    // condition wears once and the answer is how many ticks the job takes. Empty, and nothing
    // wears, when the pack holds no such tool. Call it after the job succeeded.
    [[nodiscard]] std::optional<std::uint32_t> WearTool(const luminumbra::body::BodyKey& body,
                                                        std::string_view action,
                                                        std::uint32_t hand_ticks);
    [[nodiscard]] bool Collect(std::uint64_t body, const GroundObject& held);
    // Move the pack to a placed container or retain it at its destination for retry.
    void PutDown(std::uint64_t body, const Vec3& position);
    void RetryPlacement();

private:
    SessionActionResult
    Work(const luminumbra::body::BodyKey& body, const PackRequest& request, std::uint64_t tick);
    SessionActionResult Stow(const luminumbra::body::BodyKey& body, const SessionGuard* guard);
    SessionActionResult Hold(const luminumbra::body::BodyKey& body,
                             const Containers::ItemStack& stack);
    bool Insert(std::uint64_t body, const std::string& item, const GroundObject& spent);
    ComponentCodec Codec();

    // Fixed at registration. Save validation can run on a worker while the world changes.
    std::optional<Containers::ItemTraitsTable> m_traits;
    std::deque<PendingPack> m_pending;
    std::vector<BodyPack> m_packs;
    GameSession* m_session = nullptr; // while its world is open
};

} // namespace Luminumbra::world
