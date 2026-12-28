#pragma once

// The loose props of a session: crates, barrels, pots and what is left of them.
//
// A session module. A new world has props wherever World::PropSites puts them. A prop that
// nobody touched is only a rule of the seed and costs nothing. A push, a hand, a blow or
// missing ground turns it into a record. Moving records near players become bodies of small
// solver islands (systems/PropIsland.h) and turn back into resting records when they settle.
//
// The records are one required component, so saves, hashes and joining players carry them.
// A runtime checkpoint carries the running solvers too. A world without props keeps the
// bytes and the hash it had without this module.
//
// Building, containers, power, mounts and scripted props are not here. They will need their
// own records beside LooseProp, keyed by the same ids.

#include "../body/CollisionView.h"
#include "../systems/PropIsland.h"
#include "PropSites.h"
#include "SessionModule.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

enum class LoosePropState : std::uint8_t {
    Resting,
    Loose,  // moves, or waits for a free solver island
    Held,   // carried by `holder`
    Gone,   // broken; its pieces have their own records
    Afloat, // rests on water
};

struct LooseProp {
    std::uint64_t id = 0;   // World::PropId or World::PropPieceId
    std::uint64_t kind = 0; // World::PropKind::key
    LoosePropState state = LoosePropState::Resting;
    bool cracked = false;
    std::uint32_t damage_mj = 0; // millijoules taken so far
    // Id of the avatar body that carries (Held) or drags it. Zero is nobody.
    std::uint64_t holder = 0;
    glm::dvec3 position{0.0}; // of the shape's origin
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 velocity{0.0f}; // of the centre of mass
    glm::vec3 spin{0.0f};
    double ground = 0; // the last measured height below it

    bool operator==(const LooseProp&) const = default;
};

// What a tick needs of the world. A test can supply it without a session.
struct PropWalker {
    std::uint64_t body = 0;
    glm::dvec3 feet{0.0};
    glm::dvec3 velocity{0.0};
    glm::dvec3 forward{0.0, 0.0, 1.0}; // level, unit length
    double radius = 0.3;               // of the body, in metres
    double height = 1.7;
};
struct PropBox {
    std::uint64_t id = 0;
    ::luminumbra::body::SolidDescriptor solid;
    double kilograms = 0;
};
struct PropGroundHit {
    enum class Status : std::uint8_t {
        Found,
        None,   // open space below
        Unknown // not measurable now; change nothing
    };
    Status status = Status::Unknown;
    double y = 0;
};
// A solid box that never moves, such as a boulder. It may only be turned about +Y.
struct PropBlock {
    glm::dvec3 center{0.0};
    glm::vec3 half{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
};
struct PropWater {
    double bed = 0;
    double level = 0;
};
struct PropWorld {
    // The first ground at or below a point.
    std::function<PropGroundHit(const glm::dvec3&)> ground;
    std::span<const PropWalker> walkers; // ascending by body
    // The solid things that stand on the ground near a point. Empty: there are none.
    std::function<std::vector<PropBlock>(const glm::dvec3& center, double radius)> solids = {};
    // The water over a place, if there is some.
    std::function<std::optional<PropWater>(double x, double z)> water = {};
};

enum class PropRefusal : std::uint8_t {
    None = 0,
    NothingThere,
    TooFar,
    TooHeavy,
    HandsFull,
    Taken, // somebody else has it
    NothingHeld,
    Full, // the world keeps no more moved props
};
struct PropResult {
    PropRefusal refusal = PropRefusal::None;
    std::uint64_t id = 0;
    [[nodiscard]] bool ok() const {
        return refusal == PropRefusal::None;
    }
};
[[nodiscard]] std::string_view PropRefusalText(PropRefusal refusal);

// For presentation only. Called during a tick, in the same order on every machine. A
// restored or joined world reports nothing about the past.
struct PropStepReport {
    std::uint64_t island = 0; // never reused in a session
    glm::dvec3 origin{0.0};   // the solver frame in the world
    const Systems::PropScene& scene;
    const Systems::PropStep& step;
    const std::map<std::uint64_t, glm::vec3>& before; // velocities by body
    const std::map<std::uint64_t, glm::vec3>& after;
};
struct PropDamageReport {
    std::uint64_t id = 0;
    std::uint64_t kind = 0;
    bool broke = false; // or only cracked. A break always follows a crack.
    glm::dvec3 point{0.0};
    double energy_j = 0;
    std::uint64_t tick = 0;
};
enum class PropHandling : std::uint8_t {
    PickedUp,
    SetDown,
    Thrown,
    DragStarted,
    DragStopped
};
struct PropHandsReport {
    PropHandling what{};
    std::uint64_t id = 0;
    std::uint64_t body = 0; // whose hands
    glm::dvec3 center{0.0};
    float speed_mps = 0.0f; // of a throw
};
class PropListener {
public:
    virtual ~PropListener() = default;
    // Once for each time a player takes a prop or lets go of it.
    virtual void OnPropHands(const PropHandsReport&) {}
    virtual void OnPropStep(const PropStepReport& report) = 0;
    // The solver of this island is gone, so it reports nothing more. A restored or reset world
    // closes all of its islands.
    virtual void OnPropIslandClosed(std::uint64_t /*island*/) {}
    virtual void OnPropDamage(const PropDamageReport& report) = 0;
};

struct PropFloat; // LoosePropIsland.h

class LooseProps {
public:
    static constexpr std::string_view kModule = "loose_props";
    static constexpr std::string_view kComponent = "engine.loose_prop";
    // The scoped revision of everything a prop does. Raise it when the record, the placement
    // or any rule or tuning number changes.
    static constexpr std::uint32_t kComponentVersion = 1;
    static constexpr std::size_t kMaxRecords = 4096;
    static constexpr std::size_t kMaxIslands = 8;
    static constexpr std::size_t kMaxIslandBodies = 24;

    static constexpr double kCarryKg = 25.0;
    static constexpr double kDragKg = 140.0;
    // A walker pushes what is not heavier and is stopped by what is.
    static constexpr double kPushKg = 90.0;
    static constexpr std::size_t kMaxBlockers = 16;
    static constexpr double kHandReach = 4.0;   // from the feet, like a ground object
    static constexpr double kStrikeReach = 3.5; // from the feet

    LooseProps();
    ~LooseProps();
    LooseProps(const LooseProps&) = delete;
    LooseProps& operator=(const LooseProps&) = delete;

    // Before Register. Without kinds no world has props.
    void SetKinds(World::PropKinds kinds);
    [[nodiscard]] const World::PropKinds& Kinds() const {
        return m_kinds;
    }
    // Presentation. Not state. The listener must outlive the session or be reset.
    void SetListener(PropListener* listener) {
        m_listener = listener;
    }

    // Register before a world opens. This object must outlive the registration.
    [[nodiscard]] SessionModule Module();
    [[nodiscard]] bool Register(SessionModuleHost& session, std::string& error);

    // --- Reading, between ticks ---

    // The prop wherever it is, touched or not. Empty for one that broke or never was.
    [[nodiscard]] std::optional<LooseProp> Find(std::uint64_t id) const;
    // All props whose centre is near a point, ascending by id.
    [[nodiscard]] std::vector<LooseProp> Near(const glm::dvec3& center, double radius) const;
    // The prop that a hand at `aim` would take.
    [[nodiscard]] std::optional<LooseProp> NearestTo(const glm::dvec3& aim) const;
    [[nodiscard]] std::optional<LooseProp> HeldBy(std::uint64_t body) const; // or dragged
    [[nodiscard]] const World::PropShape* ShapeOf(const LooseProp& prop) const;
    [[nodiscard]] glm::dvec3 CenterOf(const LooseProp& prop) const; // of mass
    [[nodiscard]] std::span<const LooseProp> Records() const {
        return m_props;
    }
    [[nodiscard]] std::size_t Islands() const {
        return m_islands.size();
    }

    // The heavy props that stop the bodies of these walkers, as solids for the body controller:
    // the nearest ones first. One that a walker is already inside of lets it out.
    [[nodiscard]] std::vector<::luminumbra::body::SolidDescriptor>
    Blockers(std::span<const PropWalker> walkers) const;

    // The props near a point that nobody holds, each as an upright box. Ascending by id.
    [[nodiscard]] std::vector<PropBox> Boxes(const glm::dvec3& center, double radius) const;

    // --- Actions of a player, between ticks. A refusal changes nothing. ---

    // Carries a light prop, drags a heavy one.
    PropResult PickUp(const PropWalker& hand, const glm::dvec3& aim);
    // Lets go of a dragged prop. A carried one is set down at a near aim and thrown at a
    // far one.
    PropResult Release(const PropWalker& hand, const glm::dvec3& aim);
    PropResult Strike(const PropWalker& hand, const glm::dvec3& aim);
    // When a player leaves.
    void Drop(std::uint64_t body);

    // --- Time ---

    void Advance(std::uint64_t tick, const PropWorld& world);

    // Where untouched props stand. A session supplies this from its world.
    using Sites = std::function<std::vector<World::PropSite>(World::PropCell)>;
    // For a test without a session: a new world with these props.
    void OpenForTest(Sites sites);

private:
    enum class Adoption : std::uint8_t {
        Unknown, // before the first tick
        Empty,   // an older world, or no kinds
        Fresh,   // a new world that places its props at the first tick
        Placed,
    };
    struct Island;
    struct Hit;
    using Velocities = std::map<std::uint64_t, glm::vec3>; // by prop
    enum class Course : std::uint8_t {
        Still,
        Moving,
        Leaving, // for ground or props that its island does not know
    };

    [[nodiscard]] ComponentCodec Codec();
    [[nodiscard]] Adoption Decide() const;
    [[nodiscard]] bool Capture(std::string& bytes) const;
    [[nodiscard]] bool Restore(std::string_view bytes);
    void Decode(std::span<const ComponentRecord> records) noexcept;
    [[nodiscard]] const std::vector<World::PropSite>& Cell(World::PropCell cell) const;
    void ResetSites() const;

    [[nodiscard]] const LooseProp* Record(std::uint64_t id) const;
    // The record of a prop, made now if nobody touched the prop before. Null without room.
    LooseProp* Touch(std::uint64_t id);
    LooseProp* Insert(const LooseProp& prop);
    void WakeAbove(const LooseProp& prop);
    void CloseIslandOf(std::uint64_t id);
    void CloseAllIslands();
    [[nodiscard]] Island* IslandOf(std::uint64_t id);

    void MoveHeld(const PropWorld& world);
    void CheckGround(const PropWorld& world);
    void PushFromWalkers(const PropWorld& world);
    void Push(std::uint64_t id, const glm::dvec3& impulse);
    void OpenIslands(const PropWorld& world);
    // The props that a solver must step together with this one, itself included.
    [[nodiscard]] std::vector<std::uint64_t> Companions(std::uint64_t lead);
    [[nodiscard]] bool OpenIsland(std::uint64_t lead, const PropWorld& world);
    [[nodiscard]] bool SceneOf(Island& island) const; // solids and masses by kind
    void StepIslands(const PropWorld& world, std::vector<Hit>& hits);
    // Whether the island must close.
    [[nodiscard]] bool StepIsland(Island& island, const PropWorld& world, std::vector<Hit>& hits);
    void AddObstacles(Island& island, const PropWorld& world) const;
    void TrunksChanged(const World::GrownChange& change) noexcept;
    // Empty when it is dry.
    [[nodiscard]] std::optional<PropFloat> FloatOf(const LooseProp& prop,
                                                   const PropWorld& world) const;
    void AddBuoyancy(Island& island, const PropWorld& world);
    // How a prop in water comes to rest after this step, if it does. The push of the water
    // keeps the solver from finding that out.
    [[nodiscard]] std::optional<LoosePropState> CalmInWater(const LooseProp& prop,
                                                            const glm::vec3& before,
                                                            const Systems::PropStep& step,
                                                            const PropWorld& world) const;
    [[nodiscard]] bool LostSupport(const LooseProp& prop, const PropWorld& world) const;
    [[nodiscard]] bool HangsInAir(const LooseProp& prop, const PropWorld& world) const;
    Course
    TakeMotion(const Island& island, std::uint64_t id, const PropWorld& world, glm::vec3& after);
    [[nodiscard]] bool
    LeavesFloor(const Island& island, LooseProp& prop, double speed, const PropWorld& world) const;
    [[nodiscard]] bool MeetsStranger(const Island& island, const LooseProp& prop, double speed);
    void CollectHits(const Systems::PropStep& step,
                     const Velocities& before,
                     const Velocities& after,
                     const Velocities& pushed,
                     std::vector<Hit>& hits) const;
    void RestIsland(const Island& island, const PropWorld& world);
    void SettleFar(const PropWorld& world);
    void PublishBlockers(GameSession& session);
    void RestOnGround(LooseProp& prop, const PropWorld& world) const;
    void Damage(std::uint64_t id, double energy_j);
    void Break(std::uint64_t id, double energy_j);

    World::PropKinds m_kinds;
    void ReportHands(PropHandling what, const LooseProp& prop, std::uint64_t body);

    PropListener* m_listener = nullptr;
    const GameSession* m_session = nullptr;

    // State.
    std::vector<LooseProp> m_props; // ascending by id
    Adoption m_adoption = Adoption::Unknown;
    std::vector<std::unique_ptr<Island>> m_islands;
    std::uint64_t m_next_island = 1;

    // Between a restored checkpoint and its first tick: the next component restore repeats
    // the records that the islands already belong to.
    bool m_restored = false;
    // The solids published for this tick, so that the next one can take them back.
    std::vector<::luminumbra::body::SolidKey> m_blockers;
    // Only during a tick.
    std::uint64_t m_tick = 0;
    std::uint64_t m_sequence = 0;
    // A pure function of the world, so not state.
    Sites m_test_sites;
    struct Scatter;
    mutable std::unique_ptr<Scatter> m_scatter;
    mutable std::map<World::PropCell, std::vector<World::PropSite>> m_cells;
};

} // namespace Luminumbra::world
