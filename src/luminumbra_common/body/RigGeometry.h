#pragma once

// Immutable authority geometry of a semantic body rig (luminumbra.body_rig.v1).
//
// Everything here is quantized to integers so two hosts that read the same companion hold
// bit-identical data and the authority digest never depends on float formatting. Lengths are
// micrometres, unit quaternion components, ratios and fractions are millionths, and angles are
// thousandths of a degree. Visual bindings (palette indices, skins, masks, LOD) live in
// RigCompanion.h and never enter this structure, so a cosmetic change cannot move reach, view
// origin, hit volumes or step heights.
//
// This header is neutral engine code: it includes no client, renderer or gameplay header.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::body {

inline constexpr std::string_view kRigSchema = "luminumbra.body_rig.v1";
inline constexpr uint32_t kRigVersion = 1;

// Fixed-point scale for lengths (1 micrometre), unit quaternions and fractions.
inline constexpr int32_t kRigUnit = 1'000'000;

// Work limits (see the body controller count budgets); exceeded declarations are refused.
inline constexpr size_t kMaxRigFrames = 48; // roles plus sockets
inline constexpr size_t kMaxRigHurtShapes = 32;
inline constexpr size_t kMaxRigStructuralShapes = 8;
inline constexpr size_t kMaxRigHeldShapes = 4;
inline constexpr size_t kMaxRigChains = 16;
inline constexpr size_t kMaxRigStances = 6;
inline constexpr size_t kMaxRigGaitGroups = 4;
inline constexpr size_t kMaxRigFilterPairs = 32;
inline constexpr size_t kMaxRigActionPaths = 16;
inline constexpr size_t kMaxRigIdLength = 32;

struct QVec3 {
    int32_t x = 0, y = 0, z = 0;
    friend bool operator==(const QVec3&, const QVec3&) = default;
};

// Unit quaternion, sign-normalized so that w >= 0.
struct QQuat {
    int32_t x = 0, y = 0, z = 0, w = kRigUnit;
    friend bool operator==(const QQuat&, const QQuat&) = default;
};

struct QFrame {
    QVec3 position;
    QQuat rotation;
    friend bool operator==(const QFrame&, const QFrame&) = default;
};

enum class RigPlan : uint8_t {
    Biped,
    Quadruped,
    Fish,
    Bird
};
enum class RigSide : uint8_t {
    None,
    Left,
    Right
};
enum class ChainKind : uint8_t {
    Limb,
    Wing,
    Fin,
    Tail,
    Spine
};
enum class SocketKind : uint8_t {
    Grip,
    SupportHand,
    Sight,
    ItemOrigin,
    Shield,
    Carry,
    Seat,
    Stirrup,
    Attachment
};
enum class ShapeKind : uint8_t {
    Capsule,
    Sphere,
    Box
};

// Capabilities granted to a generated plan. A capability is only granted when its binding
// requirements validated, and unrelated optional capabilities are simply absent.
enum RigCapability : uint32_t {
    kCapView = 1u << 0,          // an eye frame, or a mapped eye pair
    kCapItemUse = 1u << 1,       // a grip socket
    kCapBipedGait = 1u << 2,     // two supports, one per side
    kCapQuadrupedGait = 1u << 3, // four supports, two per side
    kCapLift = 1u << 4,          // a pair of functional wings
    kCapSwim = 1u << 5,          // a spine chain that can carry a body wave
};

// Socket occupants allowed to use a socket.
enum SocketOccupant : uint8_t {
    kOccupantItem = 1u << 0,
    kOccupantHand = 1u << 1,
    kOccupantRider = 1u << 2,
    kOccupantAttachment = 1u << 3,
};

struct RigRole {
    std::string id;
    RigSide side = RigSide::None;
    uint8_t ordinal = 0;
    int16_t parent = -1; // index into RigGeometry::roles; always lower than this role's own index
    bool isVirtual = false;
    QFrame local; // rest frame relative to the parent role (to the model for the root)
    int32_t swingMilliDeg = 0;
    int32_t twistMilliDeg = 0;
    uint8_t importance = 0;
    int32_t massPpm = 0; // millionths of the body mass carried by this role
    int32_t motorLimit = 0;
    friend bool operator==(const RigRole&, const RigRole&) = default;
};

struct RigChain {
    std::string id;
    ChainKind kind = ChainKind::Limb;
    std::vector<uint16_t> roles; // root to tip, each the parent of the next
    uint16_t effector = 0;       // the last role of the chain
    bool support = false;        // the effector carries weight (foot or paw)
    QVec3 pole;                  // bend pole direction, unit length in micro-units
    QVec3 planeNormal;           // contact plane normal, unit length in micro-units
    int32_t planeOffset = 0;     // contact plane offset along the normal
    int32_t effectorExtent = 0;  // reach beyond the effector origin (hand or foot length)
    int32_t reach = 0;           // derived: summed rest segment lengths plus the extent
    friend bool operator==(const RigChain&, const RigChain&) = default;
};

struct RigSocket {
    std::string id;
    SocketKind kind = SocketKind::Grip;
    uint16_t role = 0;
    QFrame local; // right-handed, unscaled; +Z working direction, +Y up
    uint8_t occupants = 0;
    int16_t chain = -1;        // chain that must reach the socket, or -1
    int32_t requiredReach = 0; // derived: rest distance from the chain root to this socket
    friend bool operator==(const RigSocket&, const RigSocket&) = default;
};

struct RigShape {
    ShapeKind kind = ShapeKind::Capsule;
    uint16_t role = 0;
    QFrame local;
    QVec3 dimensions; // capsule: radius, half height; sphere: radius; box: half extents
    bool sensor = false;
    uint16_t region = 0; // hurt region identifier (hurt shapes only)
    friend bool operator==(const RigShape&, const RigShape&) = default;
};

struct RigStance {
    std::string id;
    std::vector<RigShape> shapes;
    friend bool operator==(const RigStance&, const RigStance&) = default;
};

struct RigHeldShape {
    uint16_t socket = 0;
    RigShape shape;
    friend bool operator==(const RigHeldShape&, const RigHeldShape&) = default;
};

struct RigGaitSupport {
    uint16_t chain = 0;
    int32_t phasePpm = 0;  // start of the stance interval in [0, 1) cycle
    int32_t stancePpm = 0; // stance interval length in (0, 1) cycle
    friend bool operator==(const RigGaitSupport&, const RigGaitSupport&) = default;
};

struct RigGaitGroup {
    std::string id;
    int32_t stride = 0; // distance covered per cycle
    std::vector<RigGaitSupport> supports;
    friend bool operator==(const RigGaitGroup&, const RigGaitGroup&) = default;
};

struct RigEnvelope {
    int32_t height = 0;
    int32_t radius = 0;
    int32_t stepHeight = 0;
    friend bool operator==(const RigEnvelope&, const RigEnvelope&) = default;
};

struct RigGeometry {
    RigPlan plan = RigPlan::Biped;
    uint32_t capabilities = 0;
    std::vector<RigRole> roles;
    std::vector<RigChain> chains;
    std::vector<RigSocket> sockets;
    std::vector<RigStance> stances;
    std::vector<RigHeldShape> heldShapes;
    std::vector<RigShape> hurtShapes;
    std::vector<std::array<uint16_t, 2>> selfFilter; // adjacent role pairs that never collide
    std::vector<RigGaitGroup> gait;
    std::vector<uint16_t> actionPaths;
    RigEnvelope envelope;
    // Derived from the rest frames above; recomputed and compared on every read.
    QVec3 viewOrigin;                     // eye frame, or the midpoint of the mapped eye pair
    std::vector<uint16_t> eyeRoles;       // one eye frame or two paired eyes
    std::vector<uint16_t> protectedRoles; // ancestors of every active effector, sorted
    friend bool operator==(const RigGeometry&, const RigGeometry&) = default;
};

} // namespace luminumbra::body
