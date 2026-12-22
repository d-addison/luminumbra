#pragma once

// sim.destruction - deterministic DESTRUCTIBLE objects: damage -> crack -> break
// -> support loss -> debris -> settle/freeze, with a staged event stream and a
// terrain-carve hook. Contract and rationale: docs/destruction.md.
//
// MODEL
//   * Authority only. Callers queue integer damage requests; tick() applies them
//     in (stable_id, arrival) order, then releases pending fragments, steps the
//     private DebrisWorld one fixed tick and reads poses back into the
//     component. The component is the entire saved/replicated truth; bodies are
//     a derived view rebuilt lazily after a restore.
//   * Stages: Intact -> Cracked (crack-stage chips fall) -> Broken (links cut
//     around the hit, unsupported pieces fall in waves by hop distance) ->
//     Settled (nothing in flight). Grounded fragments always stay as the stump.
//   * Debris: awake dynamic bodies are capped per region; overflow collapses in
//     place to rubble. Sleeping or aged-out debris freezes to static rubble at a
//     quantised pose; rubble beyond its cap culls oldest-first.
//   * Carve: when the object breaks, each carve sphere is handed once to the
//     injected CarveHook (server wiring: PrepareTerrainVoxelEdit + EditTerrainVoxel
//     + NotifyGroundObjectEdit). A carve that applied is never re-applied.
//
// GATING: a registry with no DestructibleComponent does ZERO work, never creates
// the debris world (so never leases Jolt) and contributes nothing to any hash.

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include <entt/entity/fwd.hpp>

#include "../components/DestructionComponents.h"
#include "../destruction/DebrisContacts.h"
#include "../destruction/FractureSet.h"

namespace Luminumbra::Systems {

enum class DestructionEventType : std::uint8_t {
    Cracked = 0,          // first threshold crossed; crack-stage chips released
    Broken = 1,           // break threshold crossed; links cut
    SupportLost = 2,      // fragment lost support; param = wave (hop) index
    FragmentReleased = 3, // fragment became a dynamic body
    FragmentSettled = 4,  // fragment froze to rubble; param = 1 if frozen early by the active cap
    ObjectSettled = 5,    // nothing left in flight (collapse complete)
    CarveApplied = 6,     // every carve sphere applied
    CarveRefused = 7,     // param 0 = no hook, 1 = terrain path kept refusing
    RubbleCulled = 8,     // rubble removed by the region cap
    FragmentLost = 9,     // fell out of the world; removed
};

struct DestructionEvent {
    std::uint32_t tick = 0;
    DestructionEventType type = DestructionEventType::Cracked;
    std::uint64_t stable_id = 0;
    std::uint8_t fragment = 0xFF; // 0xFF = whole object
    std::int32_t param = 0;
};

struct DamageRequest {
    std::uint64_t stable_id = 0;
    std::int32_t amount = 0;                  // plain integer damage; <= 0 is ignored
    std::int32_t hit_mm[3] = {0, 0, 0};       // world hit point
    std::int32_t dir_milli[3] = {0, 1000, 0}; // hit direction * 1000 (need not be unit)
};

struct CarveRequest {
    std::uint64_t stable_id = 0;
    std::uint32_t sphere_index = 0;
    std::int32_t center_mm[3] = {0, 0, 0}; // world
    std::int32_t radius_mm = 0;
};
// Return true when the terrain edit was applied. A false return is retried for up
// to kCarveRetryLimit ticks, then the carve is refused.
using CarveHook = std::function<bool(const CarveRequest&)>;

struct DestructibleSpec {
    std::uint64_t stable_id = 0;
    std::int32_t origin_mm[3] = {0, 0, 0};
    std::uint8_t yaw_quarter = 0;
    std::int32_t ground_y_mm = 0;
    std::int32_t crack_threshold = 100;
    std::int32_t break_threshold = 200;
    std::int32_t cut_radius_mm = 1200;
    std::int32_t impulse_mm_s = 3000;
};

struct DestructionStats {
    std::uint32_t objects = 0;
    std::uint32_t free_fragments = 0;
    std::uint32_t rubble_fragments = 0;
    std::uint32_t unresolved_objects = 0; // digest not registered; left inert
    std::uint32_t dropped_events = 0;
    bool debris_world_created = false;
};

inline constexpr std::size_t kMaxDestructionEvents = 4096;

// Initial component for a freshly placed intact object; false if the set has no fragments.
bool initialise_destructible(Components::DestructibleComponent& out,
                             const Destruction::FractureSet& set,
                             const DestructibleSpec& spec);

// Hash of one component's simulation truth (runtime-only fields excluded).
std::uint64_t destructible_hash(const Components::DestructibleComponent& component);

class DestructionSystem {
public:
    DestructionSystem();
    ~DestructionSystem();
    DestructionSystem(const DestructionSystem&) = delete;
    DestructionSystem& operator=(const DestructionSystem&) = delete;

    // Returns the set's digest, which components reference. Registering the same
    // digest again replaces nothing and returns the same value.
    std::uint64_t register_fracture(std::shared_ptr<const Destruction::FractureSet> set);
    const Destruction::FractureSet* find_fracture(std::uint64_t digest) const;

    const Destruction::FractureLibrary& fracture_library() const;
    // Discard transient bodies, impacts and queued damage when replacing a world.
    void reset_world();

    void set_carve_hook(CarveHook hook);
    // Replace the height source (empty restores flat ground). Call again after
    // external terrain edits. Successful carve hooks invalidate tiles automatically.
    void set_terrain_height_sampler(Destruction::TerrainHeightSampler sampler);
    // Copy a complete snapshot before tick. Omitted avatars leave the debris world.
    void set_avatar_proxies(std::span<const Destruction::AvatarProxy> proxies);
    void queue_damage(const DamageRequest& request);

    void tick(entt::registry& registry, std::uint32_t tick);

    // Remove this object's debris-world bodies and mark the view stale so the next
    // tick rebuilds it from the component. Call before destroying the entity and
    // after applying a replicated snapshot.
    void invalidate_view(Components::DestructibleComponent& component);

    // Events since the last clear_events(), in emission order (not hashed).
    const std::vector<DestructionEvent>& events() const {
        return m_events;
    }
    const std::vector<Destruction::DebrisImpact>& impacts() const {
        return m_impacts;
    }
    void clear_events();

    // Folds every destructible (sorted by stable_id) into `seed`. With zero
    // instances returns `seed` unchanged.
    std::uint64_t state_hash(const entt::registry& registry, std::uint64_t seed) const;

    DestructionStats stats(const entt::registry& registry) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::vector<DestructionEvent> m_events;
    std::vector<Destruction::DebrisImpact> m_impacts;
};

} // namespace Luminumbra::Systems
