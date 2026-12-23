#pragma once

// DebrisWorld: a private, single-threaded Jolt world that hosts destruction
// fragments. It is deliberately separate from systems/PhysicsSystem: that world
// captures body owners for saves with a sphere/capsule-only shape set, a fixed
// owner cap and body-slot history coupling, none of which can host box debris
// without a save-format rewrite. Here the destructible component is the saved
// truth and bodies are a rebuildable view, so a private world is enough.
//
// Rules: fixed 30 Hz step (2 collision sub-steps), single-threaded job system,
// layers where static bodies never collide with each other, bodies created in a
// deterministic order by the caller. Same input sequence -> same result in one
// build; cross-machine bit equality is not claimed (clients rebuild debris from
// the replicated seed and snap to authoritative rest poses; see docs).

#include <array>
#include <cstdint>
#include <memory>
#include <span>

#include "destruction/DebrisContacts.h"

namespace Luminumbra::Destruction {

inline constexpr std::uint32_t kDebrisMaxBodies = 8192;
inline constexpr float kDebrisStepSeconds = 1.0f / 30.0f;
inline constexpr std::int32_t kTerrainTileMm = 32000;

struct DebrisBox {
    ContactIdentity owner{ContactKind::Destructible};
    float position[3] = {0, 0, 0};    // metres, body origin
    float rotation[4] = {0, 0, 0, 1}; // xyzw
    float center[3] = {0, 0, 0};      // box centre in body space, metres
    float half_extents[3] = {0.1f, 0.1f, 0.1f};
    float mass_kg = 1.0f;
};

struct DebrisBodyState {
    float position[3] = {0, 0, 0};
    float rotation[4] = {0, 0, 0, 1};
    float linear_velocity[3] = {0, 0, 0};
    float angular_velocity[3] = {0, 0, 0};
    bool asleep = false;
    bool dynamic = false;
};

class DebrisWorld {
public:
    DebrisWorld();
    ~DebrisWorld();
    DebrisWorld(const DebrisWorld&) = delete;
    DebrisWorld& operator=(const DebrisWorld&) = delete;

    // Handles are non-zero. 0 means failure (capacity) and is safe to store.
    std::uint32_t add_box(const DebrisBox& box, bool dynamic);
    // Static slab whose top face is at y, centred at (x, z), square half extent.
    std::uint32_t add_ground(float y, float x, float z, float half_extent);
    std::uint32_t
    add_terrain(std::int32_t x_mm, std::int32_t z_mm, const TerrainHeightSampler& sampler);
    std::uint32_t add_avatar(const AvatarProxy& proxy);
    void move_avatar(std::uint32_t handle, const AvatarProxy& proxy);
    std::array<std::int32_t, 3> center_mm(std::uint32_t handle) const;
    void remove(std::uint32_t handle);
    // static -> dynamic with velocities (m/s, rad/s)
    void release(std::uint32_t handle, const float linear[3], const float angular[3]);
    // dynamic -> static at the current pose
    void freeze(std::uint32_t handle);
    bool read(std::uint32_t handle, DebrisBodyState& out) const;
    // Sorted strongest contact per pair. The span is valid until the next step.
    std::span<const DebrisImpact> step();

    std::uint32_t body_count() const;
    std::uint32_t awake_dynamic_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace Luminumbra::Destruction
