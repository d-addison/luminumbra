#include "CreatureFlight.h"

#include "CreatureBodyCodec.h"
#include "CreatureBrainSystem.h"

#include "../components/CircadianComponents.h"
#include "../components/MortalComponents.h"
#include "../core/DeterministicMath.h"

#include <algorithm>
#include <limits>
#include <vector>

namespace luminumbra::ai {
namespace {

namespace Comp = ::Luminumbra::Components;
namespace dm = ::Luminumbra::DeterministicMath;
using Mode = Comp::CreatureFlightMode;
using Move = std::function<bool(entt::entity, const ::Luminumbra::Vec3&)>;

constexpr float kEps = 1.0e-5f;
constexpr float kRadiansPerDegree = 0.017453292519943295f;
constexpr float kSlopeProbeM = 2.0f;       // distance of the four slope samples around a site
constexpr std::uint32_t kReplanTicks = 10; // a flyer without a landing site rescans this often
constexpr float kTakeoffSpeedFraction = 0.5f;
constexpr float kLandingSpeedFraction = 0.6f;
constexpr float kFleePrecipitationMargin = 0.25f; // a fleeing flyer accepts this much worse weather
constexpr float kVoluntaryActivity = 0.5f; // circadian activity needed to take off unprompted
constexpr float kLandActivity = 0.3f;      // below this a calm flyer comes down
constexpr float kTouchdownM = 0.05f;
constexpr float kSnapLandingM = 3.0f; // this near the site a landing flyer turns freely
constexpr float kTakeoffDoneFraction = 0.9f;
constexpr float kMinSlowFraction = 0.2f; // least speed kept while the ground ahead rises fast
constexpr float kClimbMargin = 0.8f;     // share of the climb rate counted on to clear a rise
constexpr int kLookSamples = 6;

// Bearings tried around the heading when looking for a landing site: ahead first.
struct Bearing {
    float cos;
    float sin;
};
constexpr Bearing kBearings[8] = {{1.0f, 0.0f},
                                  {0.70710678f, 0.70710678f},
                                  {0.70710678f, -0.70710678f},
                                  {0.0f, 1.0f},
                                  {0.0f, -1.0f},
                                  {-0.70710678f, 0.70710678f},
                                  {-0.70710678f, -0.70710678f},
                                  {-1.0f, 0.0f}};

struct Flyer {
    const CreatureFlightParams& p;
    const FlightTerrain& t;
    float dt;
    std::uint64_t id;
    Comp::CreatureComponent& cr;
    Comp::TransformComponent& tf;
    Comp::CreatureFlightComponent& f;
    Comp::CreatureLocomotionStateComponent* motion; // null when the creature has none
    CreatureAction action;
    float activity;
    float precipitation;
};

float Clamp(float value, float low, float high) {
    return value < low ? low : (value > high ? high : value);
}

void SetMode(Comp::CreatureFlightComponent& f, Mode mode) {
    f.mode = mode;
    f.mode_ticks = 0;
}

void Normalize(float& x, float& z) {
    const float length = dm::Sqrt(x * x + z * z);
    if (length > kEps) {
        x /= length;
        z /= length;
    }
}

bool Directed(const Flyer& a) {
    return a.action == CreatureAction::Flee || a.action == CreatureAction::Hunt;
}

float WishLength(const Flyer& a) {
    return dm::Sqrt(a.cr.wish_x * a.cr.wish_x + a.cr.wish_z * a.cr.wish_z);
}

// Turns the heading toward (dx, dz) by at most the turn rate for this tick.
void TurnToward(Flyer& a, float dx, float dz) {
    auto& f = a.f;
    const float length = dm::Sqrt(dx * dx + dz * dz);
    if (length <= kEps)
        return;
    dx /= length;
    dz /= length;
    const float step = a.p.turn_rate_deg_s * kRadiansPerDegree * a.dt;
    const float cos_step = dm::Cos(step);
    const float dot = f.heading_x * dx + f.heading_z * dz;
    if (dot >= cos_step) {
        f.heading_x = dx;
        f.heading_z = dz;
        return;
    }
    const float cross = f.heading_x * dz - f.heading_z * dx;
    const float sin_step = cross >= 0.0f ? dm::Sin(step) : -dm::Sin(step);
    const float nx = f.heading_x * cos_step - f.heading_z * sin_step;
    const float nz = f.heading_x * sin_step + f.heading_z * cos_step;
    f.heading_x = nx;
    f.heading_z = nz;
    Normalize(f.heading_x, f.heading_z);
}

// A circle of the species' radius that starts tangent to the heading, on the side of `circle_dir`.
void StartOrbit(Flyer& a) {
    auto& f = a.f;
    const float side = static_cast<float>(f.circle_dir);
    f.anchor_x = a.tf.position.x - f.heading_z * side * a.p.circle_radius_m;
    f.anchor_z = a.tf.position.z + f.heading_x * side * a.p.circle_radius_m;
}

void OrbitHeading(const Flyer& a, float& dx, float& dz) {
    const auto& f = a.f;
    const float cx = a.tf.position.x - f.anchor_x;
    const float cz = a.tf.position.z - f.anchor_z;
    const float radius = dm::Sqrt(cx * cx + cz * cz);
    if (radius < 0.1f)
        return;
    const float rx = cx / radius;
    const float rz = cz / radius;
    const float side = static_cast<float>(f.circle_dir);
    const float error = Clamp((a.p.circle_radius_m - radius) / a.p.circle_radius_m, -1.0f, 1.0f);
    dx = -rz * side + rx * error;
    dz = rx * side + rz * error;
}

bool SearchSite(Flyer& a) {
    auto& f = a.f;
    const float x = a.tf.position.x;
    const float z = a.tf.position.z;
    if (FlightLandingSiteValid(a.p, a.t, x, z)) {
        f.anchor_x = x;
        f.anchor_z = z;
        return f.site_valid = true;
    }
    for (int ring = 1; ring <= 3; ++ring) {
        const float reach = a.p.landing_search_m * static_cast<float>(ring) / 3.0f;
        for (const Bearing& bearing : kBearings) {
            const float dx = f.heading_x * bearing.cos - f.heading_z * bearing.sin;
            const float dz = f.heading_x * bearing.sin + f.heading_z * bearing.cos;
            const float sx = x + dx * reach;
            const float sz = z + dz * reach;
            if (FlightLandingSiteValid(a.p, a.t, sx, sz)) {
                f.anchor_x = sx;
                f.anchor_z = sz;
                return f.site_valid = true;
            }
        }
    }
    return f.site_valid = false;
}

float DistanceToSite(const Flyer& a) {
    const float dx = a.f.anchor_x - a.tf.position.x;
    const float dz = a.f.anchor_z - a.tf.position.z;
    return dm::Sqrt(dx * dx + dz * dz);
}

// Why a flyer in the air should come down: it wants to be on the ground, is tired or the day or
// the weather has turned.
bool WantsLanding(const Flyer& a) {
    switch (a.action) {
        case CreatureAction::Graze:
        case CreatureAction::Rest:
        case CreatureAction::Sleep:
        case CreatureAction::Drink:
            return true;
        default:
            break;
    }
    if (a.f.energy <= a.p.land_energy)
        return true;
    const float margin = a.action == CreatureAction::Flee ? kFleePrecipitationMargin : 0.0f;
    if (a.precipitation >= a.p.max_precipitation + margin)
        return true;
    return a.action != CreatureAction::Flee && a.activity < kLandActivity;
}

void UpdateMode(Flyer& a) {
    auto& f = a.f;
    const auto& p = a.p;
    if (f.mode == Mode::Landing) {
        const bool fit = f.energy >= p.min_flee_energy &&
                         a.precipitation < p.max_precipitation + kFleePrecipitationMargin;
        if (a.action == CreatureAction::Flee && fit)
            SetMode(f, Mode::Flying);
        return;
    }
    if (WantsLanding(a)) {
        SetMode(f, Mode::Landing);
        f.site_valid = false;
        return;
    }
    switch (f.mode) {
        case Mode::TakingOff:
            if (f.agl >= kTakeoffDoneFraction * p.cruise_agl_m) {
                if (Directed(a)) {
                    SetMode(f, Mode::Flying);
                } else {
                    SetMode(f, Mode::Circling);
                    StartOrbit(a);
                }
            }
            break;
        case Mode::Flying:
            if (!Directed(a)) {
                SetMode(f, Mode::Circling);
                StartOrbit(a);
            }
            break;
        case Mode::Circling:
            if (Directed(a))
                SetMode(f, Mode::Flying);
            break;
        default:
            break;
    }
}

float SpeedFor(const Flyer& a, float site_distance) {
    const auto& p = a.p;
    switch (a.f.mode) {
        case Mode::TakingOff:
            return p.cruise_speed_mps * kTakeoffSpeedFraction;
        case Mode::Flying:
            return a.action == CreatureAction::Flee ? p.flee_speed_mps : p.cruise_speed_mps;
        case Mode::Landing:
            if (!a.f.site_valid)
                return p.cruise_speed_mps;
            return std::min(p.cruise_speed_mps * kLandingSpeedFraction, 0.5f + site_distance);
        default:
            return p.cruise_speed_mps;
    }
}

void DesiredHeading(const Flyer& a, float site_distance, float& dx, float& dz) {
    dx = a.f.heading_x;
    dz = a.f.heading_z;
    switch (a.f.mode) {
        case Mode::Flying:
            if (WishLength(a) > kEps) {
                dx = a.cr.wish_x;
                dz = a.cr.wish_z;
            }
            break;
        case Mode::Circling:
            OrbitHeading(a, dx, dz);
            break;
        case Mode::Landing:
            if (a.f.site_valid && site_distance > kEps) {
                dx = a.f.anchor_x - a.tf.position.x;
                dz = a.f.anchor_z - a.tf.position.z;
            }
            break;
        default:
            break;
    }
}

// Drops a flyer to the ground where it is: a dead one, or one whose species lost its flight data.
void DropToGround(entt::registry& registry,
                  entt::entity entity,
                  Comp::CreatureFlightComponent& f,
                  const FlightTerrain& terrain) {
    auto& position = registry.get<Comp::TransformComponent>(entity).position;
    position.y = terrain.Surface(position.x, position.z);
    registry.patch<Comp::TransformComponent>(entity);
    f.agl = 0.0f;
    f.vertical_speed = 0.0f;
    f.site_valid = false;
    SetMode(f, Mode::Grounded);
    if (auto* motion = registry.try_get<Comp::CreatureLocomotionStateComponent>(entity))
        *motion = {0.0f, 0.0f, 0.0f, true};
}

void BeginTakeoff(Flyer& a) {
    auto& f = a.f;
    if (WishLength(a) > kEps) {
        f.heading_x = a.cr.wish_x;
        f.heading_z = a.cr.wish_z;
        Normalize(f.heading_x, f.heading_z);
    }
    f.circle_dir = (a.id & 1u) != 0 ? 1 : -1;
    f.site_valid = false;
    f.vertical_speed = 0.0f;
    f.agl = a.tf.position.y - a.t.Surface(a.tf.position.x, a.tf.position.z);
    SetMode(f, Mode::TakingOff);
}

std::uint32_t UrgeTicks(const Flyer& a) {
    // 1x to 2x the species' wait, spread by the creature's identity so a flock does not leave at
    // once.
    const std::uint64_t mix = (a.id * 0x9E3779B97F4A7C15ull) >> 48;
    const float spread = static_cast<float>(mix) / 65535.0f;
    return static_cast<std::uint32_t>(a.p.ground_urge_seconds / a.dt * (1.0f + spread));
}

// Returns true when the creature left the ground.
bool StepGrounded(Flyer& a) {
    auto& f = a.f;
    if (f.mode_ticks != std::numeric_limits<std::uint32_t>::max())
        ++f.mode_ticks;
    f.energy = Clamp(f.energy + a.dt / a.p.recover_seconds, 0.0f, 1.0f);
    f.agl = 0.0f;
    if (WishLength(a) <= kEps)
        return false;
    const bool flee = a.action == CreatureAction::Flee && f.energy >= a.p.min_flee_energy &&
                      a.precipitation < a.p.max_precipitation + kFleePrecipitationMargin;
    const bool urge = a.action == CreatureAction::Wander && f.energy >= a.p.min_takeoff_energy &&
                      a.activity >= kVoluntaryActivity && a.precipitation < a.p.max_precipitation &&
                      f.mode_ticks >= UrgeTicks(a);
    if (!flee && !urge)
        return false;
    BeginTakeoff(a);
    return true;
}

// Moves an airborne flyer for one tick. Returns true when it touched down.
bool StepAirborne(entt::registry& registry, Flyer& a, entt::entity entity, const Move& move) {
    auto& f = a.f;
    const auto& p = a.p;
    auto& position = a.tf.position;
    if (f.mode_ticks != std::numeric_limits<std::uint32_t>::max())
        ++f.mode_ticks;
    f.energy = Clamp(f.energy - a.dt / p.flight_seconds, 0.0f, 1.0f);
    UpdateMode(a);
    if (f.mode == Mode::Landing && !f.site_valid && f.mode_ticks % kReplanTicks == 0)
        SearchSite(a);

    const bool sited = f.mode == Mode::Landing && f.site_valid;
    const float site_distance = sited ? DistanceToSite(a) : 0.0f;
    float speed = SpeedFor(a, site_distance);
    float dx = f.heading_x;
    float dz = f.heading_z;
    DesiredHeading(a, site_distance, dx, dz);
    if (sited && site_distance <= kSnapLandingM) {
        const float length = dm::Sqrt(dx * dx + dz * dz);
        if (length > kEps) {
            f.heading_x = dx / length;
            f.heading_z = dz / length;
        }
    } else {
        TurnToward(a, dx, dz);
    }

    // Look ahead along the heading for ground that rises in the way.
    const float here = a.t.Surface(position.x, position.z);
    const float reach = std::max(speed, p.cruise_speed_mps * 0.5f) * p.lookahead_s;
    float ahead = here;
    float limit = speed;
    for (int k = 1; k <= kLookSamples; ++k) {
        const float along = reach * static_cast<float>(k) / static_cast<float>(kLookSamples);
        const float surface_ahead =
            a.t.Surface(position.x + f.heading_x * along, position.z + f.heading_z * along);
        const float rise = surface_ahead + p.min_clearance_m - position.y;
        ahead = std::max(ahead, surface_ahead);
        // Slow down so the climb rate can lift the flyer over this point before it arrives.
        if (rise > 0.0f)
            limit = std::min(limit, along * p.climb_rate_mps * kClimbMargin / rise);
    }
    const bool final_approach = sited && site_distance <= reach;
    float target_agl = p.cruise_agl_m;
    if (sited) {
        const float glide = std::max(p.cruise_speed_mps * kLandingSpeedFraction, kEps);
        target_agl = std::min(target_agl, site_distance * p.descent_rate_mps / glide);
    }
    float target_y = here + target_agl;
    if (!final_approach) {
        target_y = std::max(target_y, ahead + p.min_clearance_m);
        speed = std::max(limit, speed * kMinSlowFraction);
    }
    target_y = std::min(target_y, here + p.max_agl_m);
    const float dy =
        Clamp(target_y - position.y, -p.descent_rate_mps * a.dt, p.climb_rate_mps * a.dt);

    float travel = speed * a.dt;
    if (sited)
        travel = std::min(travel, site_distance);
    ::Luminumbra::Vec3 next = position;
    next.x += f.heading_x * travel;
    next.z += f.heading_z * travel;
    const float surface = a.t.Surface(next.x, next.z);
    // The hard floor is waived while climbing out of the grass and while settling onto a site.
    const bool soft_floor = sited || f.mode == Mode::TakingOff;
    const float clearance = soft_floor ? 0.0f : p.min_clearance_m;
    next.y = Clamp(position.y + dy, surface + clearance, surface + p.max_agl_m);

    const ::Luminumbra::Vec3 before = position;
    if (move) {
        if (!move(entity, next)) {
            // Refused by the region or species rules: turn on the spot instead of stopping dead.
            const float side = static_cast<float>(f.circle_dir);
            TurnToward(a, -f.heading_z * side, f.heading_x * side);
            f.vertical_speed = 0.0f;
            return false;
        }
    } else {
        registry.patch<Comp::TransformComponent>(
            entity, [&](auto& transform) { transform.position = next; });
    }
    // The mover may have placed the creature somewhere else than asked: read the result back.
    const float vx = (position.x - before.x) / a.dt;
    const float vy = (position.y - before.y) / a.dt;
    const float vz = (position.z - before.z) / a.dt;
    f.vertical_speed = vy;
    f.agl = position.y - a.t.Surface(position.x, position.z);
    a.cr.wish_x = vx;
    a.cr.wish_z = vz;
    if (sited && DistanceToSite(a) <= kTouchdownM && f.agl <= kTouchdownM) {
        if (FlightLandingSiteValid(p, a.t, f.anchor_x, f.anchor_z)) {
            position.y = a.t.Ground(position.x, position.z);
            f.agl = 0.0f;
            f.vertical_speed = 0.0f;
            f.site_valid = false;
            SetMode(f, Mode::Grounded);
            a.cr.wish_x = 0.0f;
            a.cr.wish_z = 0.0f;
            if (a.motion)
                *a.motion = {0.0f, 0.0f, 0.0f, true};
            return true;
        }
        f.site_valid = false; // the ground is not what it was: look again
    }
    if (a.motion)
        *a.motion = {vx, vy, vz, false};
    return false;
}

} // namespace

bool FlightLandingSiteValid(const CreatureFlightParams& params,
                            const FlightTerrain& terrain,
                            float x,
                            float z) {
    const float ground = terrain.Ground(x, z);
    if (ground - terrain.Water(x, z) < params.water_margin_m)
        return false;
    const float reach = params.max_landing_slope * kSlopeProbeM;
    const float probes[4][2] = {
        {x + kSlopeProbeM, z}, {x - kSlopeProbeM, z}, {x, z + kSlopeProbeM}, {x, z - kSlopeProbeM}};
    for (const auto& probe : probes) {
        const float other = terrain.Ground(probe[0], probe[1]);
        const float drop = other > ground ? other - ground : ground - other;
        if (drop > reach || other <= terrain.Water(probe[0], probe[1]))
            return false;
    }
    return true;
}

float FlightHeightAt(
    const CreatureFlightParams& params, const FlightTerrain& terrain, float agl, float x, float z) {
    return terrain.Surface(x, z) + Clamp(agl, params.min_clearance_m, params.max_agl_m);
}

CreatureFlightStats RunCreatureFlightOnTick(entt::registry& registry,
                                            float dt,
                                            const CreatureSpeciesRegistry* species,
                                            const FlightTerrain& terrain,
                                            const CreatureTickAdmission* admission,
                                            bool stable_identity,
                                            const Move& move,
                                            bool natural_lives) {
    CreatureFlightStats stats;
    if (species == nullptr || !(dt > 0.0f))
        return stats;
    std::vector<entt::entity> flyers;
    for (const auto entity : registry.view<Comp::CreatureComponent, Comp::TransformComponent>()) {
        if (admission && !admission->Allows(entity))
            continue;
        const auto* kind = species->Find(registry.get<Comp::CreatureComponent>(entity).species_id);
        const bool has_state = registry.all_of<Comp::CreatureFlightComponent>(entity);
        if (!has_state && !(kind && kind->flight))
            continue;
        // Body-driven creatures keep their own movement rules for now.
        if (registry.all_of<BodyWishSource>(entity) ||
            registry.all_of<CreatureBodyComponent>(entity))
            continue;
        flyers.push_back(entity);
    }
    OrderCreatureParticipants(registry, flyers, stable_identity);
    for (const auto entity : flyers) {
        auto& cr = registry.get<Comp::CreatureComponent>(entity);
        const auto* kind = species->Find(cr.species_id);
        if (!registry.all_of<Comp::CreatureFlightComponent>(entity))
            registry.emplace<Comp::CreatureFlightComponent>(entity);
        auto& f = registry.get<Comp::CreatureFlightComponent>(entity);
        const auto* mortal = registry.try_get<Comp::MortalComponent>(entity);
        const bool dead = cr.eaten || (mortal && mortal->dead != 0);
        if (dead || !(kind && kind->flight)) {
            if (f.mode != Mode::Grounded)
                DropToGround(registry, entity, f, terrain);
            continue;
        }
        auto& tf = registry.get<Comp::TransformComponent>(entity);
        const auto* clock = registry.try_get<Comp::CircadianComponent>(entity);
        auto flight = *kind->flight;
        const float speed_scale = SimGrowthOf(natural_lives, kind, mortal).speed / 1000.0f;
        flight.cruise_speed_mps *= speed_scale;
        flight.flee_speed_mps *= speed_scale;
        Flyer a{flight,
                terrain,
                dt,
                CreatureSeedIdentity(registry, entity, stable_identity),
                cr,
                tf,
                f,
                registry.try_get<Comp::CreatureLocomotionStateComponent>(entity),
                static_cast<CreatureAction>(cr.last_action),
                clock ? clock->activity : 1.0f,
                terrain.Precipitation(tf.position.x, tf.position.z)};
        if (f.mode == Mode::Grounded) {
            if (StepGrounded(a))
                ++stats.took_off;
        } else if (StepAirborne(registry, a, entity, move)) {
            registry.patch<Comp::TransformComponent>(entity);
            ++stats.landed;
        }
        if (f.mode != Mode::Grounded)
            ++stats.airborne;
    }
    return stats;
}

} // namespace luminumbra::ai
