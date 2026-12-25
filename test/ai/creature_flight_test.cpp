// Shared creature flight: take-off, circling, landing, flee-to-air, weather, night, terrain
// avoidance, and proof that species without flight data behave exactly as before.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <entt/entt.hpp>

#include "ai/CreatureBrainSystem.h"
#include "ai/CreatureFlight.h"
#include "ai/CreatureFlightParams.h"
#include "ai/CreaturePersistence.h"
#include "ai/CreatureSpeciesRegistry.h"
#include "components/CircadianComponents.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"
#include "components/MortalComponents.h"
#include "world/ActiveRegionLedger.h"

namespace {

namespace Comp = ::Luminumbra::Components;
namespace ai = ::luminumbra::ai;
using Mode = Comp::CreatureFlightMode;
using ai::CreatureAction;

constexpr float kDt = 1.0f / 30.0f;

struct World {
    ai::CreatureSpeciesRegistry species;
    std::uint16_t flyer = 0;
    std::uint16_t walker = 0;
    ai::FlightTerrain terrain;
    ai::CreatureFlightParams params;

    World() {
        std::string error;
        EXPECT_TRUE(species.AddFromJsonText(R"({"id":"test_flyer","flight":{}})", error)) << error;
        EXPECT_TRUE(species.AddFromJsonText(R"({"id":"test_walker"})", error)) << error;
        for (const auto& kind : species.all()) {
            if (kind.id == "test_flyer")
                flyer = kind.species_id();
            if (kind.id == "test_walker")
                walker = kind.species_id();
        }
    }
};

entt::entity Spawn(entt::registry& r,
                   std::uint16_t species,
                   float x,
                   float z,
                   float y = 0.0f,
                   CreatureAction action = CreatureAction::Wander) {
    const auto e = r.create();
    auto& tf = r.emplace<Comp::TransformComponent>(e);
    tf.position = {x, y, z};
    auto& cr = r.emplace<Comp::CreatureComponent>(e);
    cr.species_id = species;
    cr.last_action = static_cast<std::uint8_t>(action);
    return e;
}

// A flyer already in the air, as a save or a promotion would leave it.
entt::entity SpawnAirborne(entt::registry& r,
                           const World& w,
                           float x,
                           float z,
                           float agl,
                           Mode mode,
                           CreatureAction action) {
    const auto e = Spawn(r, w.flyer, x, z, w.terrain.Surface(x, z) + agl, action);
    auto& f = r.emplace<Comp::CreatureFlightComponent>(e);
    f.mode = mode;
    f.agl = agl;
    f.heading_x = 1.0f;
    f.heading_z = 0.0f;
    f.anchor_x = x;
    f.anchor_z = z;
    return e;
}

// Runs `ticks` flight steps. `before` may set the action and wish for the tick.
ai::CreatureFlightStats RunTicks(entt::registry& r,
                                 const World& w,
                                 int ticks,
                                 const std::function<void(int)>& before = {},
                                 const std::function<void(int)>& after = {}) {
    ai::CreatureFlightStats total;
    for (int i = 0; i < ticks; ++i) {
        if (before)
            before(i);
        const auto s = ai::RunCreatureFlightOnTick(r, kDt, &w.species, w.terrain);
        total.took_off += s.took_off;
        total.landed += s.landed;
        total.airborne = s.airborne;
        if (after)
            after(i);
    }
    return total;
}

void Drive(entt::registry& r, entt::entity e, CreatureAction action, float wx, float wz) {
    auto& cr = r.get<Comp::CreatureComponent>(e);
    cr.last_action = static_cast<std::uint8_t>(action);
    cr.wish_x = wx;
    cr.wish_z = wz;
}

const Comp::CreatureFlightComponent& Flight(const entt::registry& r, entt::entity e) {
    return r.get<Comp::CreatureFlightComponent>(e);
}

::Luminumbra::Vec3 Pos(const entt::registry& r, entt::entity e) {
    return r.get<Comp::TransformComponent>(e).position;
}

float Agl(const entt::registry& r, const World& w, entt::entity e) {
    const auto p = Pos(r, e);
    return p.y - w.terrain.Surface(p.x, p.z);
}

float HorizontalDistance(float ax, float az, float bx, float bz) {
    return std::sqrt((ax - bx) * (ax - bx) + (az - bz) * (az - bz));
}

std::uint32_t Bits(float v) {
    return std::bit_cast<std::uint32_t>(v);
}

// --- Species data ---------------------------------------------------------------------------

TEST(CreatureFlightData, AbsentBlockMeansNoFlight) {
    World w;
    EXPECT_TRUE(w.species.Find(w.flyer)->flight.has_value());
    EXPECT_FALSE(w.species.Find(w.walker)->flight.has_value());
}

TEST(CreatureFlightData, BadValuesAreRefusedWithTheFieldName) {
    const auto refused = [](const std::string& flight) {
        ai::CreatureSpeciesRegistry species;
        std::string error;
        EXPECT_FALSE(species.AddFromJsonText(R"({"id":"bird","flight":)" + flight + "}", error))
            << flight;
        return error;
    };
    EXPECT_NE(refused(R"({"cruise_speed_mps": -1})").find("flight.cruise_speed_mps"),
              std::string::npos);
    EXPECT_NE(refused(R"({"cruise_speed_mps": "fast"})").find("flight.cruise_speed_mps"),
              std::string::npos);
    EXPECT_NE(refused(R"({"wingspan": 3})").find("wingspan"), std::string::npos);
    EXPECT_NE(refused("[1]").find("flight"), std::string::npos);
    // Cross checks: a flee that is slower than cruise, a ceiling under the clearance, a circle
    // too tight for the turn rate and energies that overlap.
    EXPECT_FALSE(refused(R"({"cruise_speed_mps": 8, "flee_speed_mps": 6})").empty());
    EXPECT_FALSE(refused(R"({"min_clearance_m": 30, "cruise_agl_m": 10})").empty());
    EXPECT_FALSE(refused(R"({"circle_radius_m": 1})").empty());
    EXPECT_FALSE(refused(R"({"land_energy": 0.5, "min_flee_energy": 0.25})").empty());
}

// --- Take-off, flee, circling ---------------------------------------------------------------

TEST(CreatureFlight, FleeingFlyerTakesOffAndClimbsToCruiseAltitude) {
    World w;
    entt::registry r;
    const auto e = Spawn(r, w.flyer, 0.0f, 0.0f);
    float peak = 0.0f;
    const auto stats = RunTicks(
        r,
        w,
        300,
        [&](int) { Drive(r, e, CreatureAction::Flee, 5.0f, 0.0f); },
        [&](int) { peak = std::max(peak, Agl(r, w, e)); });
    EXPECT_EQ(stats.took_off, 1);
    EXPECT_EQ(Flight(r, e).mode, Mode::Flying);
    EXPECT_NEAR(Agl(r, w, e), w.params.cruise_agl_m, 1.0f);
    EXPECT_LE(peak, w.params.max_agl_m);
    EXPECT_GT(Pos(r, e).x, 30.0f) << "a fleeing flyer should move off along its wish";
}

TEST(CreatureFlight, ClimbAndSpeedStayWithinTheSpeciesLimits) {
    World w;
    entt::registry r;
    const auto e = Spawn(r, w.flyer, 0.0f, 0.0f);
    auto last = Pos(r, e);
    float worst_climb = 0.0f;
    float worst_speed = 0.0f;
    RunTicks(
        r,
        w,
        300,
        [&](int) { Drive(r, e, CreatureAction::Flee, 5.0f, 0.0f); },
        [&](int) {
            const auto p = Pos(r, e);
            worst_climb = std::max(worst_climb, std::abs(p.y - last.y) / kDt);
            worst_speed = std::max(worst_speed, HorizontalDistance(p.x, p.z, last.x, last.z) / kDt);
            last = p;
        });
    EXPECT_LE(worst_climb, std::max(w.params.climb_rate_mps, w.params.descent_rate_mps) + 0.01f);
    EXPECT_LE(worst_speed, w.params.flee_speed_mps + 0.01f);
}

TEST(CreatureFlight, ACalmFlyerTakesOffOnItsOwnAfterTheGroundWait) {
    World w;
    entt::registry r;
    const auto e = Spawn(r, w.flyer, 0.0f, 0.0f);
    // Never within the minimum wait of the species.
    RunTicks(r, w, static_cast<int>(w.params.ground_urge_seconds / kDt) - 5, [&](int) {
        Drive(r, e, CreatureAction::Wander, 1.0f, 0.0f);
    });
    EXPECT_EQ(Flight(r, e).mode, Mode::Grounded);
    // Within twice the wait it is up.
    RunTicks(r, w, static_cast<int>(w.params.ground_urge_seconds / kDt) + 10, [&](int) {
        Drive(r, e, CreatureAction::Wander, 1.0f, 0.0f);
    });
    EXPECT_NE(Flight(r, e).mode, Mode::Grounded);
}

TEST(CreatureFlight, CirclingKeepsItsRadiusAltitudeSpeedAndTurnLimits) {
    World w;
    entt::registry r;
    const auto e = SpawnAirborne(
        r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Circling, CreatureAction::Wander);
    auto& flight = r.get<Comp::CreatureFlightComponent>(e);
    flight.circle_dir = 1;
    flight.anchor_x = 0.0f;
    flight.anchor_z =
        w.params.circle_radius_m; // the centre lies on the +z side of a heading toward +x
    flight.mode = Mode::Circling;
    const float max_turn = w.params.turn_rate_deg_s * 0.017453292f * kDt;
    float hx = flight.heading_x;
    float hz = flight.heading_z;
    float widest = 0.0f;
    float narrowest = 1.0e9f;
    float highest = 0.0f;
    float lowest = 1.0e9f;
    float fastest = 0.0f;
    float sharpest = 0.0f;
    auto last = Pos(r, e);
    RunTicks(
        r,
        w,
        900,
        [&](int) { Drive(r, e, CreatureAction::Wander, 1.0f, 0.0f); },
        [&](int i) {
            const auto& f = Flight(r, e);
            EXPECT_EQ(f.mode, Mode::Circling) << "tick " << i;
            const auto p = Pos(r, e);
            const float distance = HorizontalDistance(p.x, p.z, f.anchor_x, f.anchor_z);
            if (i > 300) { // after it has settled onto the circle
                widest = std::max(widest, distance);
                narrowest = std::min(narrowest, distance);
            }
            highest = std::max(highest, Agl(r, w, e));
            lowest = std::min(lowest, Agl(r, w, e));
            fastest = std::max(fastest, HorizontalDistance(p.x, p.z, last.x, last.z) / kDt);
            const float dot = std::clamp(f.heading_x * hx + f.heading_z * hz, -1.0f, 1.0f);
            sharpest = std::max(sharpest, std::acos(dot));
            hx = f.heading_x;
            hz = f.heading_z;
            last = p;
        });
    EXPECT_LE(widest, w.params.circle_radius_m * 1.25f);
    EXPECT_GE(narrowest, w.params.circle_radius_m * 0.75f);
    EXPECT_LE(highest, w.params.max_agl_m);
    EXPECT_GE(lowest, w.params.min_clearance_m - 0.01f);
    EXPECT_LE(fastest, w.params.cruise_speed_mps + 0.01f);
    EXPECT_LE(sharpest, max_turn + 1.0e-4f);
}

// --- Landing --------------------------------------------------------------------------------

TEST(CreatureFlight, ARestingFlyerLandsOnFlatDryGroundAndStaysThere) {
    World w;
    entt::registry r;
    const auto e = SpawnAirborne(
        r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Circling, CreatureAction::Rest);
    const auto stats =
        RunTicks(r, w, 900, [&](int) { Drive(r, e, CreatureAction::Rest, 0.0f, 0.0f); });
    EXPECT_EQ(stats.landed, 1);
    EXPECT_EQ(Flight(r, e).mode, Mode::Grounded);
    EXPECT_NEAR(Pos(r, e).y, 0.0f, 1.0e-4f);
    EXPECT_FLOAT_EQ(Agl(r, w, e), 0.0f);
    EXPECT_EQ(r.get<Comp::CreatureComponent>(e).wish_x, 0.0f);
}

TEST(CreatureFlight, ALandingFlyerNeverSettlesInWater) {
    World w;
    w.terrain.ground = [](float, float) {
        return 0.0f;
    };
    // Water on the whole east side: only x <= 0 is dry.
    w.terrain.water = [](float x, float) {
        return x > 0.0f ? 2.0f : -1.0e9f;
    };
    entt::registry r;
    const auto e =
        SpawnAirborne(r, w, 10.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Rest);
    const auto stats =
        RunTicks(r, w, 1800, [&](int) { Drive(r, e, CreatureAction::Rest, 0.0f, 0.0f); });
    ASSERT_EQ(stats.landed, 1);
    const auto p = Pos(r, e);
    EXPECT_LE(p.x, -w.params.water_margin_m);
    EXPECT_TRUE(ai::FlightLandingSiteValid(w.params, w.terrain, p.x, p.z));
}

TEST(CreatureFlight, ALandingFlyerNeverSettlesOnASteepSlope) {
    World w;
    // Flat below x = -20, a 60 % slope from there on.
    w.terrain.ground = [](float x, float) {
        return x < -20.0f ? 0.0f : 0.6f * (x + 20.0f);
    };
    entt::registry r;
    const auto e =
        SpawnAirborne(r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Rest);
    const auto stats =
        RunTicks(r, w, 1800, [&](int) { Drive(r, e, CreatureAction::Rest, 0.0f, 0.0f); });
    ASSERT_EQ(stats.landed, 1);
    const auto p = Pos(r, e);
    EXPECT_LE(p.x, -22.0f);
    EXPECT_TRUE(ai::FlightLandingSiteValid(w.params, w.terrain, p.x, p.z));
}

TEST(CreatureFlight, WithNoSiteInReachItKeepsFlyingInsteadOfLandingBadly) {
    World w;
    w.terrain.ground = [](float, float) {
        return 0.0f;
    };
    w.terrain.water = [](float, float) {
        return 5.0f;
    }; // a lake as far as it can look
    entt::registry r;
    const auto e =
        SpawnAirborne(r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Rest);
    // Keep it fed so tiredness does not force the issue: only the missing site decides.
    RunTicks(r, w, 600, [&](int) {
        Drive(r, e, CreatureAction::Rest, 0.0f, 0.0f);
        r.get<Comp::CreatureFlightComponent>(e).energy = 1.0f;
    });
    EXPECT_NE(Flight(r, e).mode, Mode::Grounded);
    EXPECT_GE(Agl(r, w, e), w.params.min_clearance_m - 0.01f);
}

// --- Terrain, weather, night ----------------------------------------------------------------

TEST(CreatureFlight, AWallInTheWayIsClearedAndTheClearanceIsKept) {
    World w;
    w.terrain.ground = [](float x, float) {
        return x > 100.0f ? 25.0f : 0.0f;
    };
    entt::registry r;
    const auto e =
        SpawnAirborne(r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Flee);
    float lowest = 1.0e9f;
    RunTicks(
        r,
        w,
        1800,
        [&](int) { Drive(r, e, CreatureAction::Flee, 5.0f, 0.0f); },
        [&](int) {
            lowest = std::min(lowest, Agl(r, w, e));
            EXPECT_LE(Agl(r, w, e), w.params.max_agl_m + 0.01f);
        });
    EXPECT_GT(Pos(r, e).x, 130.0f) << "it should have crossed the wall";
    EXPECT_GE(lowest, w.params.min_clearance_m - 0.01f);
}

TEST(CreatureFlight, WaterIsTreatedAsTheSurfaceToStayAbove) {
    World w;
    w.terrain.ground = [](float, float) {
        return -10.0f;
    };
    w.terrain.water = [](float, float) {
        return 0.0f;
    };
    entt::registry r;
    const auto e =
        SpawnAirborne(r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Flee);
    RunTicks(r, w, 300, [&](int) { Drive(r, e, CreatureAction::Flee, 5.0f, 0.0f); });
    EXPECT_GE(Pos(r, e).y, w.params.min_clearance_m - 0.01f);
}

TEST(CreatureFlight, HeavyRainKeepsFlyersDownAndBringsThemDown) {
    World w;
    w.terrain.precipitation = [](float, float) {
        return 1.0f;
    };
    entt::registry r;
    const auto grounded = Spawn(r, w.flyer, 0.0f, 0.0f);
    RunTicks(r, w, 3000, [&](int) { Drive(r, grounded, CreatureAction::Wander, 1.0f, 0.0f); });
    EXPECT_EQ(Flight(r, grounded).mode, Mode::Grounded);

    const auto up = SpawnAirborne(
        r, w, 50.0f, 50.0f, w.params.cruise_agl_m, Mode::Circling, CreatureAction::Wander);
    RunTicks(r, w, 1, [&](int) { Drive(r, up, CreatureAction::Wander, 1.0f, 0.0f); });
    EXPECT_EQ(Flight(r, up).mode, Mode::Landing);
}

TEST(CreatureFlight, AFlyerWillNotFlushIntoAStormWithoutEnergy) {
    World w;
    entt::registry r;
    const auto e = Spawn(r, w.flyer, 0.0f, 0.0f);
    r.emplace<Comp::CreatureFlightComponent>(e).energy = w.params.min_flee_energy * 0.5f;
    RunTicks(r, w, 30, [&](int) { Drive(r, e, CreatureAction::Flee, 5.0f, 0.0f); });
    EXPECT_EQ(Flight(r, e).mode, Mode::Grounded) << "too tired to flee into the air";
}

TEST(CreatureFlight, NightKeepsADayFlyerOnTheGroundAndBringsItDown) {
    World w;
    entt::registry r;
    const auto sleeper = Spawn(r, w.flyer, 0.0f, 0.0f);
    r.emplace<Comp::CircadianComponent>(sleeper).activity = 0.0f;
    RunTicks(r, w, 3000, [&](int) { Drive(r, sleeper, CreatureAction::Wander, 1.0f, 0.0f); });
    EXPECT_EQ(Flight(r, sleeper).mode, Mode::Grounded);

    const auto up = SpawnAirborne(
        r, w, 50.0f, 50.0f, w.params.cruise_agl_m, Mode::Circling, CreatureAction::Wander);
    r.emplace<Comp::CircadianComponent>(up).activity = 0.1f;
    RunTicks(r, w, 1, [&](int) { Drive(r, up, CreatureAction::Wander, 1.0f, 0.0f); });
    EXPECT_EQ(Flight(r, up).mode, Mode::Landing);
}

TEST(CreatureFlight, ATiredFlyerComesDown) {
    World w;
    entt::registry r;
    const auto e = SpawnAirborne(
        r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Circling, CreatureAction::Wander);
    r.get<Comp::CreatureFlightComponent>(e).energy = w.params.land_energy;
    RunTicks(r, w, 1, [&](int) { Drive(r, e, CreatureAction::Wander, 1.0f, 0.0f); });
    EXPECT_EQ(Flight(r, e).mode, Mode::Landing);
}

// --- Safety and bookkeeping -----------------------------------------------------------------

TEST(CreatureFlight, ADeadFlyerFallsToTheGround) {
    World w;
    entt::registry r;
    const auto e =
        SpawnAirborne(r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Flee);
    r.emplace<Comp::MortalComponent>(e).dead = 1;
    RunTicks(r, w, 1);
    EXPECT_EQ(Flight(r, e).mode, Mode::Grounded);
    EXPECT_FLOAT_EQ(Pos(r, e).y, 0.0f);
}

TEST(CreatureFlight, ARefusedMoveTurnsTheFlyerInsteadOfFreezingIt) {
    World w;
    entt::registry r;
    const auto e =
        SpawnAirborne(r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Flee);
    const auto refuse = [](entt::entity, const ::Luminumbra::Vec3&) {
        return false;
    };
    const float before = Flight(r, e).heading_x;
    for (int i = 0; i < 20; ++i) {
        Drive(r, e, CreatureAction::Flee, 5.0f, 0.0f);
        ai::RunCreatureFlightOnTick(r, kDt, &w.species, w.terrain, nullptr, false, refuse);
    }
    EXPECT_FLOAT_EQ(Pos(r, e).x, 0.0f);
    EXPECT_LT(Flight(r, e).heading_x, before);
}

TEST(CreatureFlight, TheStepIsDeterministic) {
    const auto run = [] {
        World w;
        entt::registry r;
        std::vector<entt::entity> flock;
        for (int i = 0; i < 4; ++i)
            flock.push_back(Spawn(r, w.flyer, 7.0f * static_cast<float>(i), 3.0f));
        std::vector<std::uint32_t> trace;
        RunTicks(r, w, 1500, [&](int tick) {
            for (std::size_t i = 0; i < flock.size(); ++i)
                Drive(r,
                      flock[i],
                      (tick / 300 + static_cast<int>(i)) % 3 == 0 ? CreatureAction::Flee
                                                                  : CreatureAction::Wander,
                      1.0f,
                      static_cast<float>(i) - 1.5f);
        });
        for (const auto e : flock) {
            const auto p = Pos(r, e);
            trace.insert(trace.end(),
                         {Bits(p.x),
                          Bits(p.y),
                          Bits(p.z),
                          Bits(Flight(r, e).energy),
                          static_cast<std::uint32_t>(Flight(r, e).mode)});
        }
        return trace;
    };
    EXPECT_EQ(run(), run());
}

// A save written mid-flight and loaded into a fresh registry continues exactly like the original.
TEST(CreatureFlight, SaveAndReloadMidFlightGivesTheSameFuture) {
    World w;
    entt::registry original;
    const auto e =
        SpawnAirborne(original, w, 5.0f, 2.0f, 12.0f, Mode::Circling, CreatureAction::Wander);
    original.emplace<Comp::CreatureRegionComponent>(e).persistent_id = 1;
    original.emplace<Comp::CreatureCoarseComponent>(e);
    const auto drive = [](entt::registry& r, entt::entity who, int tick) {
        Drive(r, who, tick % 400 < 200 ? CreatureAction::Wander : CreatureAction::Flee, 1.0f, 0.5f);
    };
    RunTicks(original, w, 137, [&](int t) { drive(original, e, t); });
    // A session brings the owning region up to date before each save; this test has no session.
    const auto own_region = [](entt::registry& r, entt::entity who) {
        const auto region = Luminumbra::world::ActiveRegionLedger::region_at(
            r.get<Comp::TransformComponent>(who).position);
        auto& owner = r.get<Comp::CreatureRegionComponent>(who);
        owner.owner_x = region.x;
        owner.owner_z = region.z;
    };
    own_region(original, e);

    const auto bytes = ai::SerializeCreatureSnapshot(ai::BuildCreatureSnapshot(original));
    ai::CreatureSnapshot loaded;
    std::string error;
    ASSERT_TRUE(ai::LoadCreatureSnapshot(bytes, loaded, error)) << error;
    entt::registry restored;
    ai::ApplyCreatureSnapshot(restored, loaded);
    ASSERT_EQ(restored.view<Comp::CreatureFlightComponent>().size(), 1u);
    const auto copy = *restored.view<Comp::CreatureFlightComponent>().begin();

    RunTicks(original, w, 600, [&](int t) { drive(original, e, 137 + t); });
    RunTicks(restored, w, 600, [&](int t) { drive(restored, copy, 137 + t); });
    own_region(original, e);
    own_region(restored, copy);

    EXPECT_EQ(ai::SerializeCreatureSnapshot(ai::BuildCreatureSnapshot(original)),
              ai::SerializeCreatureSnapshot(ai::BuildCreatureSnapshot(restored)));
    EXPECT_EQ(Bits(Pos(original, e).y), Bits(Pos(restored, copy).y));
}

// A flyer that was in the air and a coarse step later returns at the same height above ground.
TEST(CreatureFlight, PromotionKeepsTheHeightAboveTheNewGround) {
    World w;
    w.terrain.ground = [](float x, float) {
        return x * 0.1f;
    };
    const float at_start = ai::FlightHeightAt(w.params, w.terrain, 12.0f, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(at_start, 12.0f);
    EXPECT_FLOAT_EQ(ai::FlightHeightAt(w.params, w.terrain, 12.0f, 100.0f, 0.0f), 22.0f);
    // Never inside the clearance, never above the ceiling, whatever was saved.
    EXPECT_FLOAT_EQ(ai::FlightHeightAt(w.params, w.terrain, -4.0f, 0.0f, 0.0f),
                    w.params.min_clearance_m);
    EXPECT_FLOAT_EQ(ai::FlightHeightAt(w.params, w.terrain, 1.0e6f, 0.0f, 0.0f),
                    w.params.max_agl_m);
    w.terrain.water = [](float, float) {
        return 3.0f;
    };
    EXPECT_FLOAT_EQ(ai::FlightHeightAt(w.params, w.terrain, 12.0f, 0.0f, 0.0f), 15.0f);
}

// --- Species without flight data ------------------------------------------------------------

TEST(CreatureFlight, SpeciesWithoutFlightDataBehaveBitIdenticallyToBefore) {
    World w;
    const auto build = [&](entt::registry& r) {
        std::vector<entt::entity> all;
        for (int i = 0; i < 6; ++i) {
            const auto e =
                Spawn(r, w.walker, 3.0f * static_cast<float>(i), 2.0f * static_cast<float>(i % 3));
            r.get<Comp::CreatureComponent>(e).is_predator = i == 5;
            r.get<Comp::CreatureComponent>(e).hunger = i == 5 ? 0.9f : 0.1f;
            all.push_back(e);
        }
        return all;
    };
    entt::registry plain;
    entt::registry stepped;
    const auto a = build(plain);
    const auto b = build(stepped);
    for (int i = 0; i < 600; ++i) {
        ai::RunCreatureBrainSystemOnTick(plain, kDt);
        ai::RunCreatureBrainSystemOnTick(stepped, kDt);
        const auto stats = ai::RunCreatureFlightOnTick(stepped, kDt, &w.species, w.terrain);
        ASSERT_EQ(stats.airborne + stats.took_off + stats.landed, 0);
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto pa = Pos(plain, a[i]);
        const auto pb = Pos(stepped, b[i]);
        EXPECT_EQ(Bits(pa.x), Bits(pb.x)) << i;
        EXPECT_EQ(Bits(pa.y), Bits(pb.y)) << i;
        EXPECT_EQ(Bits(pa.z), Bits(pb.z)) << i;
        const auto& ca = plain.get<Comp::CreatureComponent>(a[i]);
        const auto& cb = stepped.get<Comp::CreatureComponent>(b[i]);
        EXPECT_EQ(Bits(ca.wish_x), Bits(cb.wish_x)) << i;
        EXPECT_EQ(Bits(ca.wish_z), Bits(cb.wish_z)) << i;
        EXPECT_FALSE(stepped.all_of<Comp::CreatureFlightComponent>(b[i]))
            << "a walker must not gain flight state";
    }
}

TEST(CreatureFlight, NoSpeciesTableOrNoTimeStepIsANoOp) {
    World w;
    entt::registry r;
    const auto e = Spawn(r, w.flyer, 0.0f, 0.0f);
    Drive(r, e, CreatureAction::Flee, 5.0f, 0.0f);
    const auto none = ai::RunCreatureFlightOnTick(r, kDt, nullptr, w.terrain);
    EXPECT_EQ(none.airborne, 0);
    const auto frozen = ai::RunCreatureFlightOnTick(r, 0.0f, &w.species, w.terrain);
    EXPECT_EQ(frozen.airborne, 0);
    EXPECT_FALSE(r.all_of<Comp::CreatureFlightComponent>(e));
}

TEST(CreatureFlight, AnAirborneCreatureIsNotMovedByTheBrain) {
    World w;
    entt::registry r;
    const auto e = SpawnAirborne(
        r, w, 0.0f, 0.0f, w.params.cruise_agl_m, Mode::Flying, CreatureAction::Wander);
    const auto before = Pos(r, e);
    ai::RunCreatureBrainSystemOnTick(r, kDt);
    const auto after = Pos(r, e);
    EXPECT_EQ(Bits(before.x), Bits(after.x));
    EXPECT_EQ(Bits(before.z), Bits(after.z));
}

} // namespace
