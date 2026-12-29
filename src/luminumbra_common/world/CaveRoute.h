#pragma once

#include "luminumbra/core/Types.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace luminumbra::body {
struct PreparedCollisionView;
}

namespace Luminumbra {
class JobSystem;
namespace Systems {
class SHIELD_WorldSystem;
}

namespace World {

// The signed lower corner identifies one entrance window. Positions in the
// graph are world metres. Only the producer export changes to local axes.
inline constexpr int kCaveWindowMetres = 32;
inline constexpr float kCavePitch = 0.5f;
inline constexpr float kCaveRadius = 0.4f;
inline constexpr int kCaveStandingMm = 2600;
inline constexpr int kCaveHeadroomMm = 100;
inline constexpr int kCaveClearanceMm = kCaveStandingMm + kCaveHeadroomMm;
inline constexpr float kCaveMinimumRoundTrip = 20.f;

struct CaveNode {
    Vec3 floor{};
    Vec3 normal{};
    float feet_y = 0;
    bool roofed = false;
};

struct CaveEdge {
    // Both directions use the same vertical, horizontal, vertical sweep.
    float crossing_y = 0;
};

enum class CaveAccess {
    ScenicShaft,
    Walkable
};

// Additional surface contacts around a surveyed floor socket. Local Y points into air.
enum class CaveRole {
    Floor,
    Ceiling,
    Wall
};
struct CaveMount {
    std::size_t socket;
    CaveRole role;
    Vec3 point, x, y, z;
};

struct CaveRouteEvidence;

// A certified subgraph. Edge i joins nodes i and i+1. Node zero is the
// dry exterior exit. Reversing the edges leads back to that same exit.
struct CaveRoute {
    IVec3 origin{};
    int seed = 0;
    u64 terrain = 0;
    u64 collision = 0;
    CaveAccess access = CaveAccess::ScenicShaft;
    std::vector<CaveNode> nodes;
    std::vector<CaveEdge> edges;
    // Off-path floor contacts with an independently cleared standing volume.
    std::vector<CaveNode> sockets;
    std::vector<CaveMount> mounts;
    std::shared_ptr<const CaveRouteEvidence> evidence;
    float round_trip_metres() const {
        return 2 * kCavePitch * static_cast<float>(edges.size());
    }
};

// Engine evidence includes the graph. The producer gets only local
// frames and the reserved capsule envelopes, keyed to the same opening.
std::string CaveOpeningKey(const CaveRoute& route);
std::string CaveMountManifest(const CaveRoute& route);
// Owner-thread presentation check. Only a successfully consumed survey has evidence.
bool CaveRouteCurrent(const CaveRoute& route, const Systems::SHIELD_WorldSystem& world);
std::string CaveRouteManifest(const CaveRoute& route);
std::string CaveSocketManifest(const CaveRoute& route);

class CaveRouteSurvey {
public:
    CaveRouteSurvey() = default;
    CaveRouteSurvey(const CaveRouteSurvey&) = delete;
    CaveRouteSurvey& operator=(const CaveRouteSurvey&) = delete;

    // One monotonic scheduling clock per survey. No synchronous fallback.
    bool schedule(JobSystem& jobs,
                  u64 step,
                  const Systems::SHIELD_WorldSystem& world,
                  const ::luminumbra::body::PreparedCollisionView& view,
                  IVec3 origin);
    bool ready() const;
    // Nonblocking. Discard a stale completion at the owner barrier.
    std::shared_ptr<const CaveRoute> take(const Systems::SHIELD_WorldSystem& world,
                                          const ::luminumbra::body::PreparedCollisionView& view);

private:
    struct Pending;
    std::shared_ptr<Pending> pending_;
    u64 last_step_ = 0;
    bool started_ = false;
};

} // namespace World
} // namespace Luminumbra
