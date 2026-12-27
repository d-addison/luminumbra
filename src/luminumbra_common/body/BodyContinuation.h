#pragma once

#include "body/BodyCodec.h"
#include "body/HeldMotion.h"
#include "world/GroundObjectStore.h"

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace luminumbra::body {

// The isolated host declares its durable identities before opening a world.
// Avatar order is the stable player-ID order of the outer wrapper. No live
// connection, ECS ID, character slot or callback crosses the save boundary.
struct ContinuationPlan {
    BodyKey player;
    std::vector<BodyKey> avatars;
    std::shared_ptr<const BodyProfile> profile;
    std::string item_digest;
    std::string module_digest;
    std::uint32_t policy_epoch = 0;
    MotionProfile motion;
    SweepShapeSet standing;
    // Complete frozen fixture geometry at the boundary. Absence fails closed.
    std::vector<SweepCandidate> geometry;
    // `geometry` was read from the live world around a new spawn, so none means
    // open air. Saved continuations never accept it.
    bool live_scene = false;
    // The saved bodies stand in a streamed world. The host reads the ground after
    // the load and must pass every body through CheckBodyScene before it steps one.
    bool host_checks_scene = false;
    // `avatars` comes from the save that is opened: the host of a session does not know which
    // players were in the world when it was saved.
    bool takes_saved_avatars = false;
    std::vector<TraversalDescriptor> descriptors;
    // A fresh network join gets new input epochs and no offline command buffer.
    std::optional<std::uint32_t> join_epoch;
    // Initial yaw for spawn scene gathering and clearance admission (0..kYawUnitsPerTurn-1).
    std::int32_t spawn_yaw = 0;
    // Detached hosts supply the camera through the existing session spawn point.
    bool noclip = false;
};

// The largest saved coordinate, on any axis.
inline constexpr std::int64_t kAnchorLimitMm = 16'777'216'000;
// The refusal of a body that overlaps its scene. A spawn may retry elsewhere.
inline constexpr const char* kBlockedClearance = "Blocked body clearance.";

// Binds the module pin to the exact motion policy and frozen fixture input.
// Equivalent provider registration orders have a single projection.
[[nodiscard]] std::string ContinuationModuleDigest(const ContinuationPlan& plan);

struct HeldContinuation {
    CarryObject object;
    std::optional<Luminumbra::world::GroundObject> retained;
    friend bool operator==(const HeldContinuation&, const HeldContinuation&) = default;
};

// The plan owns only its declared players. Other participants keep their own
// verb support and may refer to peers, held objects and ground in this world.
// Non-owning transient view into a live GameSession; must not outlive it.
struct CommandLinks {
    const ContinuationPlan* plan;
    const BodyRegistry& roster;
    std::span<const HeldContinuation> custody;
    const Luminumbra::world::GroundObjectStore& ground;
    // Optional world-owned Other targets outside GroundObjectStore (waiting drops, held props).
    std::function<bool(const BodyKey&, std::uint64_t)> extra_target{};

    [[nodiscard]] bool Owns(const BodyKey& key) const;
    [[nodiscard]] bool Valid(const BodyEntry& owner, const BodyEdge& edge) const;
};

enum class ControllerKind : std::uint8_t {
    Avatar = 1,
    Player = 2
};

inline bool operator==(const BodyLoad& a, const BodyLoad& b) {
    return a.gear_g == b.gear_g && a.inventory_g == b.inventory_g &&
           a.supported_g == b.supported_g && a.leg_injured == b.leg_injured &&
           a.wing_incapacitated == b.wing_incapacitated;
}

struct BodyContinuation {
    ControllerKind kind = ControllerKind::Player;
    std::uint32_t player_id = 0;
    std::string identity;
    BodyState state;
    BodyLoad load{};
    SweepShapeSet shapes;
    std::vector<BodyImpulse> pending;
    std::vector<BodyIntentV1> commands;
    std::optional<HeldContinuation> held;
    friend bool operator==(const BodyContinuation&, const BodyContinuation&) = default;
};

// The rules that every saved body obeys, whoever controls it: shape order, coordinate
// range, live queued edges, impulses of the committed tick and a walkable support.
[[nodiscard]] bool ValidContinuationState(const BodyState& state,
                                          const SweepShapeSet& shapes,
                                          std::span<const BodyImpulse> pending);

enum class BodyClearance : std::uint8_t {
    Clear,
    Blocked,
    Unsupported
};
// Checks a resting body against a finalized scene. The body's own support must be in it.
[[nodiscard]] BodyClearance CheckClearance(const BodyEntry& entry,
                                           std::span<const SweepCandidate> scene);

// Controller scalar v3 carries the BodyCodec bytes unchanged. The caller
// supplies the build's precision-tagged scalar version. Refusal is atomic.
[[nodiscard]] bool EncodeContinuation(const BodyContinuation& record,
                                      std::uint32_t version,
                                      std::span<std::uint8_t> output,
                                      std::uint32_t& size);
[[nodiscard]] bool DecodeContinuation(std::span<const std::uint8_t> bytes,
                                      std::uint32_t version,
                                      BodyContinuation& output);

[[nodiscard]] bool CaptureContinuation(const ContinuationPlan& plan,
                                       const BodyRegistry& roster,
                                       std::span<const HeldContinuation> custody,
                                       const Luminumbra::world::GroundObjectStore& ground,
                                       ControllerKind kind,
                                       std::uint32_t player_id,
                                       const std::string& identity,
                                       BodyContinuation& output);

struct RestoredBodies {
    BodyRegistry roster;
    // Same ordered owner group as the records. Bound to keys before publication.
    std::vector<BodyLoad> loads;
    std::vector<HeldContinuation> custody;
};

// Checks one restored body against the ground that its host read around it. The
// scene holds world geometry only. Other bodies come from the roster.
[[nodiscard]] bool CheckBodyScene(const ContinuationPlan& plan,
                                  const BodyRegistry& roster,
                                  const BodyKey& key,
                                  std::span<const SweepCandidate> geometry,
                                  std::string& error);

// Receives the player followed by all ordered avatars. Validates links only
// after every key, ledger, shape and private feature slice is available.
[[nodiscard]] bool RestoreContinuations(const ContinuationPlan& plan,
                                        std::span<const BodyContinuation> records,
                                        std::uint64_t tick,
                                        const std::string& identity,
                                        const Luminumbra::world::GroundObjectStore& ground,
                                        RestoredBodies& output,
                                        std::string& error,
                                        bool joining = false);
[[nodiscard]] bool AdmitSpawn(const ContinuationPlan& plan,
                              glm::vec3 anchor,
                              std::uint64_t tick,
                              RestoredBodies& output,
                              std::string& error);
[[nodiscard]] bool CanSaveSpawn(const ContinuationPlan& plan, const BodyRegistry& roster);

} // namespace luminumbra::body
