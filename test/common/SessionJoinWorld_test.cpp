#include "../support/SessionBodyWorld.h"
#include "../support/SessionJoinLink.h"
#include "../support/WaterSchedulerFixture.h"

#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/IrrigationComponents.h"
#include "luminumbra_common/components/SoilComponents.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/net/SessionJoin.h"
#include "luminumbra_common/persistence/ComponentMember.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/PlantDiseaseSystem.h"
#include "luminumbra_common/world/Residents.h"
#include "luminumbra_common/world/TerrainSpawn.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace Support = Luminumbra::TestSupport;
using namespace Luminumbra::Net;
using Luminumbra::world::GameSession;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::world::RestoredCheckpointWorld;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
using Luminumbra::world::RuntimeCheckpointSource;
using Luminumbra::World::SessionBodyKey;
using Luminumbra::world::SessionPlayers;

constexpr std::uint64_t kFingerprint = 77;
using Trace = std::map<std::uint64_t, std::uint64_t>;

constexpr std::uint64_t kOwn = 1;
constexpr std::uint64_t kFirstGuest = Luminumbra::world::kSessionCommandPlayer + 1;

std::uint64_t WorldHash(GameSession& session, const SessionPlayers& players) {
    const auto hash = players.Hash(session);
    if (!hash)
        throw std::runtime_error("World hash failed");
    return *hash;
}

class SessionJoinWorldTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    std::unique_ptr<GameSession> Fresh(SessionPlayers& players, bool persistent = false) {
        return Support::SessionBodyWorld(root.root_string(), jobs, players, {}, {}, persistent);
    }

    std::unique_ptr<GameSession> FoliageSource(const Support::HeadlessRoot& directory,
                                               SessionPlayers& players) {
        return Support::SessionBodyWorld(
            directory.root_string(), jobs, players, {}, {}, /*persistent=*/true);
    }
};

namespace body = luminumbra::body;
using Luminumbra::world::Resident;
using Luminumbra::world::Residents;

class ResidentWorldTest : public SessionJoinWorldTest {
protected:
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    const std::filesystem::path table = root.path() / Residents::kPath;

    void SetUp() override {
        SessionJoinWorldTest::SetUp();
        std::filesystem::create_directories(table.parent_path());
        std::filesystem::copy_file(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / Residents::kPath,
                                   table,
                                   std::filesystem::copy_options::overwrite_existing);
        session = FoliageSource(root, players);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
    }

    bool Tick(std::vector<SessionEvent> events = {}, std::vector<SessionInput> inputs = {}) {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        record.inputs = std::move(inputs);
        return Support::AdvanceSession(*session, avatars, players, record);
    }

    void Enter() {
        ASSERT_TRUE(session->PlacedResidents().empty());
        ASSERT_TRUE(Tick({Support::Arrival(kOwn, Support::StandingEye(*session, 100, 100))}));
        // A placement looks on fixed ticks, so it can come a little after the arrival.
        for (std::uint64_t i = 0; i <= Residents::kRetryTicks && session->PlacedResidents().empty();
             ++i)
            ASSERT_TRUE(Tick());
        ASSERT_EQ(session->PlacedResidents().size(), 2u);
    }

    void BindOwners(GameSession& receiver, const std::filesystem::path& save) const {
        const auto bytes = Support::ReadClockTestFile(save / "world_info.json");
        const auto info = nlohmann::json::parse(bytes);
        const auto owners = info.at("owner_continuation").get<std::string>();
        std::string error;
        ASSERT_TRUE(receiver.BindSavedBodies(owners, error)) << error;
    }

    std::vector<Resident> Snapshot() const {
        const auto people = session->PlacedResidents();
        return {people.begin(), people.end()};
    }

    void EditWiderThanTheRoute(bool fill);
};

TEST_F(ResidentWorldTest, FirstArrivalPlacesTwoPeopleAndTheirWalkNeverDrifts) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto home = Snapshot();
    EXPECT_EQ(home.front().pack, "villager_a");
    EXPECT_EQ(home.back().pack, "villager_b");
    EXPECT_EQ(home.back().position_mm[0] - home.front().position_mm[0], 2200);
    const auto& world = *session->GetWorldSystem();
    const auto origin = Luminumbra::World::TerrainSpawn(world);
    for (const auto& person : home) {
        const auto& p = person.position_mm;
        const auto x = static_cast<float>(p[0]) / 1000;
        const auto z = static_cast<float>(p[2]) / 1000;
        EXPECT_LE(std::abs(x - origin.x), 14);
        EXPECT_LE(std::abs(z - origin.z - 6), 12);
        EXPECT_GT(static_cast<float>(p[1]) / 1000, world.WaterLevelAt(x, z));
        EXPECT_GT(person.idle_left, 0u);
        EXPECT_EQ(person.progress, 0u);
    }
    const auto data = nlohmann::json::parse(Support::ReadClockTestFile(table));
    std::array<bool, 2> reached_end{}, came_back{};
    std::array<std::uint32_t, 2> last{};
    for (int tick = 0; tick < 1080; ++tick) {
        ASSERT_TRUE(Tick()) << tick;
        const auto people = session->PlacedResidents();
        ASSERT_EQ(people.size(), home.size());
        for (std::size_t i = 0; i < people.size(); ++i) {
            const auto& def = data.at("residents").at(i);
            const auto& person = people[i];
            const auto walk = def.at("walk_ticks").get<unsigned>();
            ASSERT_LE(person.progress, walk);
            // One step a tick, never a jump.
            ASSERT_LE(person.progress > last[i] ? person.progress - last[i]
                                                : last[i] - person.progress,
                      1u);
            last[i] = person.progress;
            const auto distance = body::RoundDiv(person.progress * def.at("speed_mm_s").get<int>(),
                                                 body::kTickDivisor);
            EXPECT_EQ(person.position_mm[2] - home[i].position_mm[2], distance);
            EXPECT_EQ(person.position_mm[0], home[i].position_mm[0]);
            EXPECT_EQ(person.yaw, person.returning ? body::kYawUnitsPerTurn / 2 : 0);
            reached_end[i] = reached_end[i] || person.progress == walk;
            came_back[i] = came_back[i] || (reached_end[i] && person.progress == 0);
        }
    }
    // On a clear route each one walks the whole way to its configured end and home again.
    for (std::size_t i = 0; i < home.size(); ++i) {
        EXPECT_TRUE(reached_end[i]) << i;
        EXPECT_TRUE(came_back[i]) << i;
    }
}

TEST_F(ResidentWorldTest, APlacementLooksOnFixedTicksSoAJoiningPeerAgrees) {
    // The arrival is not on a retry tick, so the placement waits for the next one.
    for (int i = 0; i < 4; ++i)
        ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick({Support::Arrival(kOwn, Support::StandingEye(*session, 100, 100))}));
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(Tick());
        EXPECT_TRUE(session->PlacedResidents().empty());
    }
    RuntimeCheckpointReport report;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string bytes;
    ASSERT_TRUE(captured->Encode(bytes, report)) << report.error;
    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(bytes, Fresh(joined), root.path(), report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;

    std::uint64_t placed_at = 0;
    for (std::uint64_t i = 0; i < 2 * Residents::kRetryTicks; ++i) {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        ASSERT_TRUE(std::ranges::equal(copy->session().PlacedResidents(), Snapshot()))
            << session->GetSimulationTickCount();
        if (!placed_at && !session->PlacedResidents().empty())
            placed_at = session->GetSimulationTickCount();
    }
    ASSERT_NE(placed_at, 0u);
    // Every peer counts the same ticks, so it is the first multiple after the arrival.
    EXPECT_LE(placed_at % Residents::kRetryTicks, 1u) << placed_at;
    EXPECT_GT(placed_at, 10u);
    EXPECT_EQ(WorldHash(*session, players), WorldHash(copy->session(), joined));
}

TEST_F(ResidentWorldTest, AnAnimalAtAHomeMakesTheVillagersTakeAnotherSite) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto open = Snapshot();
    // Another world of the same seed, with a deer standing where the first one lived.
    const Support::HeadlessRoot other;
    const auto copy_table = other.path() / Residents::kPath;
    std::filesystem::create_directories(copy_table.parent_path());
    std::filesystem::copy_file(
        table, copy_table, std::filesystem::copy_options::overwrite_existing);
    SessionPlayers crowd;
    std::vector<PlayerAvatar> crowd_avatars;
    auto crowded = FoliageSource(other, crowd);
    crowded->ConfigureOwnerContinuation(crowd_avatars, 0, false, false);
    const auto& first = open.front().position_mm;
    const auto deer_at = Luminumbra::Vec3(first[0], first[1], first[2]) / 1000.0f;
    namespace Comp = Luminumbra::Components;
    auto& registry = crowded->GetRegistry();
    const auto deer = registry.create();
    registry.emplace<Comp::TransformComponent>(deer).position = deer_at;
    auto& creature = registry.emplace<Comp::CreatureComponent>(deer);
    creature.species_id = Comp::CreatureSpeciesId16("deer");
    creature.move_speed = 0;
    const auto step = [&](std::vector<SessionEvent> events) {
        SessionTickRecord record;
        record.tick = crowded->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(*crowded, crowd_avatars, crowd, record);
    };
    ASSERT_TRUE(step({Support::Arrival(kOwn, Support::StandingEye(*crowded, 100, 100))}));
    for (std::uint64_t i = 0; i <= Residents::kRetryTicks && crowded->PlacedResidents().empty();
         ++i)
        ASSERT_TRUE(step({}));
    const auto moved = crowded->PlacedResidents();
    ASSERT_EQ(moved.size(), 2u);
    EXPECT_FALSE(Residents::Blocks(moved, deer_at, deer_at));
    EXPECT_NE(moved.front().position_mm, open.front().position_mm);
}

TEST_F(ResidentWorldTest, DiggingTheGroundUnderAnIdleResidentMovesItToFirmGround) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto before = Snapshot();
    const auto standing = [&](const Resident& person) {
        const auto& p = person.position_mm;
        const auto ground = session->GroundBelowMm({p[0], p[1] + 1800, p[2]});
        return ground && *ground == p[1];
    };
    ASSERT_TRUE(standing(before.front()));
    const auto& p = before.front().position_mm;
    const Luminumbra::Vec3 feet = Luminumbra::Vec3(p[0], p[1], p[2]) / 1000.0f;
    ASSERT_TRUE(session->EditTerrain(feet, 2, false));
    {
        // The edit really took the ground from under the first resident.
        const auto ground = session->GroundBelowMm({p[0], p[1] + 1800, p[2]});
        if (!ground)
            FAIL() << "Expected ground below the resident";
        ASSERT_LT(*ground, p[1] - 200);
    }
    for (std::uint64_t i = 0; i < 2 * Residents::kRetryTicks; ++i)
        ASSERT_TRUE(Tick());
    const auto after = Snapshot();
    ASSERT_EQ(after.size(), before.size());
    for (const auto& person : after)
        EXPECT_TRUE(standing(person)) << person.id;
    EXPECT_NE(after.front().position_mm, before.front().position_mm);
    // They still keep apart.
    const auto apart = [](const Resident& a, const Resident& b) {
        const auto x = a.position_mm[0] - b.position_mm[0];
        const auto z = a.position_mm[2] - b.position_mm[2];
        return x * x + z * z >= 600 * 600 || std::abs(a.position_mm[1] - b.position_mm[1]) >= 1800;
    };
    EXPECT_TRUE(apart(after.front(), after.back()));
}

// The ground under a resident, looked for from high above, so that a heap raised over it counts.
std::optional<std::int64_t> TopGround(GameSession& game, const Resident& person) {
    const auto& p = person.position_mm;
    return game.GroundBelowMm({p[0], p[1] + 12000, p[2]});
}

// An edit wider than the whole route: no place of the route keeps its old ground.
void ResidentWorldTest::EditWiderThanTheRoute(bool fill) {
    using Luminumbra::Vec3;
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto before = Snapshot();
    // Both residents walk along +z from homes 2.2 m apart, 3 m and 3.75 m long.
    const auto& first = before.front().position_mm;
    const auto& last = before.back().position_mm;
    const Vec3 middle = Vec3(static_cast<float>(first[0] + last[0]) / 2,
                             static_cast<float>(first[1]),
                             static_cast<float>(first[2]) + 1900.0f) /
                        1000.0f;
    constexpr float kRadius = 5.0f;
    ASSERT_TRUE(session->EditTerrain(middle, kRadius, fill));
    for (const auto& person : before) {
        // The old ground is gone at home and at the far end of the route alike.
        for (const auto along : {0, 3750}) {
            const std::array<std::int64_t, 3> at{
                person.position_mm[0], person.position_mm[1], person.position_mm[2] + along};
            const auto ground = session->GroundBelowMm({at[0], at[1] + 12000, at[2]});
            if (!ground)
                FAIL() << person.id;
            if (fill) {
                ASSERT_GT(*ground, at[1] + 200) << person.id << " " << along;
            } else {
                ASSERT_LT(*ground, at[1] - 200) << person.id << " " << along;
            }
        }
        const auto ground = TopGround(*session, person);
        if (!ground)
            FAIL() << "Missing ground under resident " << person.id;
        const auto x = static_cast<float>(person.position_mm[0]) / 1000;
        const auto z = static_cast<float>(person.position_mm[2]) / 1000;
        if (!fill) {
            ASSERT_GT(static_cast<float>(*ground) / 1000,
                      session->GetWorldSystem()->WaterLevelAt(x, z))
                << "the hole must stay dry for the test to mean anything";
        }
    }
    for (std::uint64_t i = 0; i < 2 * Residents::kRetryTicks; ++i)
        ASSERT_TRUE(Tick());
    const auto after = Snapshot();
    ASSERT_EQ(after.size(), before.size());
    for (std::size_t i = 0; i < after.size(); ++i) {
        // On the surface that is there now, with nothing above it: not floating, not buried.
        EXPECT_EQ(TopGround(*session, after[i]), after[i].position_mm[1]) << after[i].id;
        EXPECT_GT(std::abs(after[i].position_mm[1] - before[i].position_mm[1]), 200) << after[i].id;
    }
    const auto x = after.front().position_mm[0] - after.back().position_mm[0];
    const auto z = after.front().position_mm[2] - after.back().position_mm[2];
    EXPECT_GE(x * x + z * z, 600 * 600);
    // They go on with their routine from there, still one step a tick.
    std::array<std::uint32_t, 2> progress{after.front().progress, after.back().progress};
    for (int tick = 0; tick < 200; ++tick) {
        ASSERT_TRUE(Tick());
        const auto people = session->PlacedResidents();
        for (std::size_t i = 0; i < people.size(); ++i) {
            const auto step = people[i].progress > progress[i] ? people[i].progress - progress[i]
                                                               : progress[i] - people[i].progress;
            ASSERT_LE(step, 1u) << tick;
            progress[i] = people[i].progress;
            ASSERT_EQ(TopGround(*session, people[i]), people[i].position_mm[1]) << tick;
        }
    }
}

TEST_F(ResidentWorldTest, ADugHoleWiderThanTheRouteSeatsEveryResidentOnTheRealGround) {
    EditWiderThanTheRoute(false);
}

TEST_F(ResidentWorldTest, AHeapWiderThanTheRouteSeatsEveryResidentOnTheRealGround) {
    EditWiderThanTheRoute(true);
}

TEST_F(ResidentWorldTest, ASmallDigUnderAnIdleResidentLowersItWhereItStands) {
    using Luminumbra::Vec3;
    ASSERT_NO_FATAL_FAILURE(Enter());
    // The places a resident looks at after losing its footing move on with the fixed tick. Dig
    // on a tick for which the first resident's own place is not the first of them under any
    // order that starts from the tick, and while it is sure to still be resting at the next fixed
    // tick: only a resident that looks at its own place first stays where it is.
    constexpr std::uint64_t kRoutePlaces = 7;
    const auto ready = [&] {
        const auto now = session->GetSimulationTickCount();
        const auto next = (now / Residents::kRetryTicks + 1) * Residents::kRetryTicks;
        const auto lap = next / Residents::kRetryTicks;
        return Snapshot().front().idle_left > next - now + 3 && (lap - 1) % kRoutePlaces != 0 &&
               lap % kRoutePlaces != 0 && (lap + 1) % kRoutePlaces != 0;
    };
    for (int i = 0; i < 2000 && !ready(); ++i)
        ASSERT_TRUE(Tick());
    ASSERT_TRUE(ready()) << "no tick found to dig on";
    const auto before = Snapshot().front();
    const auto& p = before.position_mm;
    const auto level = [&](const Resident& person) {
        const auto& q = person.position_mm;
        return session->GroundBelowMm({q[0], q[1] + 1800, q[2]});
    };
    ASSERT_EQ(level(before), p[1]);
    // A shallow bowl: its lowest point is a little more than a step of footing below the feet.
    constexpr float kBowl = 2.0f;
    const Vec3 centre = Vec3(static_cast<float>(p[0]),
                             static_cast<float>(p[1]) + (kBowl - 0.4f) * 1000.0f,
                             static_cast<float>(p[2])) /
                        1000.0f;
    ASSERT_TRUE(session->EditTerrain(centre, kBowl, false));
    const auto dug = level(before);
    if (!dug)
        FAIL() << "Expected ground after digging";
    ASSERT_LT(*dug, p[1] - 200) << "the dig must be more than a step of footing";
    ASSERT_GT(*dug, p[1] - 1200) << "the dig must stay small";
    Resident after = before;
    bool lowered = false;
    for (int i = 0; i < 2 * static_cast<int>(Residents::kRetryTicks) && !lowered; ++i) {
        ASSERT_TRUE(Tick());
        after = Snapshot().front();
        lowered = after.position_mm[1] != p[1];
    }
    ASSERT_TRUE(lowered) << "the resident was left standing over the hole";
    EXPECT_EQ(after.position_mm[0], p[0]);
    EXPECT_EQ(after.position_mm[2], p[2]);
    EXPECT_EQ(after.progress, before.progress);
    EXPECT_EQ(level(after), after.position_mm[1]);
}

// A fleeing animal runs straight at the first resident's home. Without residents it gets there.
TEST_F(ResidentWorldTest, AnAnimalThatRunsAtAResidentIsStoppedBeforeIt) {
    namespace Comp = Luminumbra::Components;
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto home = Snapshot();
    const auto& p = home.front().position_mm;
    const auto at = Luminumbra::Vec3(static_cast<float>(p[0]),
                                     static_cast<float>(p[1]),
                                     static_cast<float>(p[2])) /
                    1000.0f;

    struct Run {
        bool entered = false;
        float advanced = 0.0f;
    };
    const auto flee = [&](GameSession& game,
                          std::vector<PlayerAvatar>& bodies,
                          SessionPlayers& crowd,
                          bool with_residents) {
        const auto step = [&](std::vector<SessionEvent> events) {
            SessionTickRecord record;
            record.tick = game.GetSimulationTickCount() + 1;
            record.events = std::move(events);
            return Support::AdvanceSession(game, bodies, crowd, record);
        };
        Run run;
        if (!with_residents) {
            EXPECT_TRUE(step({Support::Arrival(kOwn, Support::StandingEye(game, 100, 100))}));
        }
        auto& registry = game.GetRegistry();
        const auto make = [&](float behind, bool predator) {
            const auto entity = registry.create();
            registry.emplace<Comp::TransformComponent>(entity).position =
                at + Luminumbra::Vec3(0, 0, -behind);
            auto& creature = registry.emplace<Comp::CreatureComponent>(entity);
            creature.is_predator = predator;
            creature.hunger = predator ? 0.9f : 0.0f;
            creature.stamina = 1.0f;
            if (predator)
                creature.move_speed = 0; // it only frightens
            return entity;
        };
        // The prey is 1.6 m before the resident, its threat 3 m behind it: it runs +z.
        const auto prey = make(1.6f, false);
        make(4.6f, true);
        const auto start = registry.get<Comp::TransformComponent>(prey).position.z;
        for (int tick = 0; tick < 40; ++tick) {
            EXPECT_TRUE(step({}));
            const auto where = registry.get<Comp::TransformComponent>(prey).position;
            run.advanced = std::max(run.advanced, where.z - start);
            const auto people =
                with_residents ? game.PlacedResidents() : std::span<const Resident>(home);
            run.entered = run.entered || Residents::Blocks(people, where, where);
        }
        return run;
    };

    // The same animals in a world of the same seed without residents run into the spot.
    const Support::HeadlessRoot other;
    SessionPlayers crowd;
    std::vector<PlayerAvatar> crowd_avatars;
    auto bare = FoliageSource(other, crowd);
    bare->ConfigureOwnerContinuation(crowd_avatars, 0, false, false);
    const auto control = flee(*bare, crowd_avatars, crowd, false);
    ASSERT_TRUE(control.entered)
        << "the animal must be able to reach the home, else this proves nothing";

    const auto run = flee(*session, avatars, players, true);
    EXPECT_FALSE(run.entered);
    EXPECT_GT(run.advanced, 0.3f) << "it ran at the resident and was held short of it";
}

TEST_F(ResidentWorldTest, WalkTurnsBackAtAnOccupiedSpotAndBlocksBothKindsOfMover) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto home = session->PlacedResidents().front();
    const auto& p = home.position_mm;
    const auto feet = Luminumbra::Vec3(p[0], p[1], p[2]) / 1000.0f;
    std::string error;
    EXPECT_FALSE(session->ProbeBodySpawn(Support::StandingEye(*session, feet.x, feet.z), error));
    EXPECT_EQ(error, body::kBlockedClearance);
    const auto across = Luminumbra::Vec3(1.5f, 0, 0);
    const auto high = Luminumbra::Vec3(0, 3, 0);
    const auto people = session->PlacedResidents();
    EXPECT_TRUE(Residents::Blocks(people, feet - across, feet + across));
    EXPECT_FALSE(Residents::Blocks(people, feet - across + high, feet + across + high));
    EXPECT_TRUE(Residents::Blocks(people, feet - across + high, feet + across + high, true));
    body::BodyState start;
    start.position_mm = p;
    start.position_mm[2] -= 1000;
    const auto& shapes = session->BodyPlan()->standing;
    body::CandidateSet set;
    body::WorkBudget work;
    ASSERT_EQ(Residents::Gather(people, body::PathBoxOf(start, shapes, 2000), set, work),
              body::SweepFault::None);
    body::CastResult cast;
    body::SweepMotion motion{.start = {start.position_mm}, .delta_mm = {0, 0, 2000}};
    ASSERT_EQ(body::RelativeCast(shapes, motion, set.view(), work, cast), body::SweepFault::None);
    ASSERT_TRUE(cast.hit());
    EXPECT_EQ(cast.hits.front().target.body, home.Key());
    EXPECT_FALSE(body::WalkableContact(cast.hits.front().target, {0, 32767, 0}));
    ASSERT_TRUE(Tick({Support::Arrival(2, Support::StandingEye(*session, feet.x, feet.z + 1))}));
    for (unsigned tick = 0; tick < home.idle_left + 30; ++tick) {
        ASSERT_TRUE(Tick());
        const auto& person = session->PlacedResidents().front();
        if (person.returning) {
            EXPECT_GT(person.progress, 0u);
            EXPECT_LT(person.position_mm[2], p[2] + 1000);
            EXPECT_GT(person.idle_left, 0u);
            return;
        }
    }
    FAIL() << "The occupied walk did not turn back";
}

TEST_F(ResidentWorldTest, AnActualSwingCannotHarmAResident) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto home = session->PlacedResidents().front();
    const auto& p = home.position_mm;
    const auto feet = Luminumbra::Vec3(p[0], p[1], p[2]) / 1000.0f;
    ASSERT_TRUE(Tick({Support::Arrival(2, Support::StandingEye(*session, feet.x, feet.z - 1))}));
    const auto* entry = session->BodyRoster().Find(SessionBodyKey(2));
    ASSERT_NE(entry, nullptr);
    auto poll = Luminumbra::world::SessionWalkInput(entry->ledger.state(), 0, 0);
    body::BodyEdge edge;
    edge.verb_namespace = body::verbs::kHandling;
    edge.verb = body::verbs::kMelee;
    edge.sector = 1;
    poll.edges.push_back(edge);
    body::BodyIntentV1 command;
    const auto& profile = *session->BodyPlan()->profile;
    ASSERT_EQ(luminumbra::ai::SealLocalInput(profile, entry->ledger.state(), poll, command),
              luminumbra::ai::WishStatus::Ready);
    ASSERT_TRUE(Tick({}, {{2, Luminumbra::world::EncodeSessionIntents({&command, 1})}}));
    body::MeleeState melee;
    ASSERT_TRUE(body::ReadMelee(
        profile, session->BodyRoster().Find(SessionBodyKey(2))->ledger.state(), melee));
    ASSERT_NE(melee.phase, body::MeleePhase::Ready);
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(Tick());
        // The frozen standing capsule may stop a swing as scenery. It has no hurt volume.
        for (const auto& impact : session->BodyCombat().impacts) {
            EXPECT_EQ(impact.contact.layer, body::ContactLayer::World);
            EXPECT_FALSE(impact.id.target.valid());
        }
        ASSERT_EQ(session->PlacedResidents().size(), 2u);
        EXPECT_EQ(session->PlacedResidents().front().position_mm, p);
        EXPECT_EQ(session->BodyRoster().Find(home.Key()), nullptr);
    }
}

TEST_F(ResidentWorldTest, ABodyThatCameToRestAgainstAnIdleResidentCanEnterTheWorldAgain) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto home = session->PlacedResidents().front();
    const auto& p = home.position_mm;
    const auto feet = Luminumbra::Vec3(p[0], p[1], p[2]) / 1000.0f;
    ASSERT_TRUE(Tick({Support::Arrival(2, Support::StandingEye(*session, feet.x, feet.z - 1))}));
    const auto key = SessionBodyKey(2);
    // The resident pauses at home first, so the walker comes to rest against it.
    for (int i = 0; i < 30; ++i) {
        auto walk = Support::WalkBytes(*session, key, 0, 1);
        ASSERT_FALSE(walk.empty());
        ASSERT_TRUE(Tick({}, {{2, std::move(walk)}}));
    }
    ASSERT_EQ(session->PlacedResidents().front().position_mm, p);
    const auto* entry = session->BodyRoster().Find(key);
    ASSERT_NE(entry, nullptr);
    const auto state = entry->ledger.state();
    // Thirty ticks of walking into it moved the body no further than the resident.
    EXPECT_LT(state.position_mm[2], p[2]);
    body::CandidateSet near;
    body::WorkBudget work;
    ASSERT_EQ(
        Residents::Gather(
            session->PlacedResidents(), body::PathBoxOf(state, entry->shapes, 20), near, work),
        body::SweepFault::None);
    ASSERT_GT(near.count, 0u);
    body::SweepFault fault{};
    const auto gap =
        body::Separation(entry->shapes, {state.position_mm, state.yaw}, near.view(), 0, fault);
    ASSERT_EQ(fault, body::SweepFault::None);
    // Resting contact: inside the margin a walking resident keeps, outside obstruction.
    ASSERT_LT(gap, body::kDistanceSlackMm);
    ASSERT_GE(gap, body::kObstructedGapMm);

    const auto at = Luminumbra::Vec3(static_cast<float>(state.position_mm[0]),
                                     static_cast<float>(state.position_mm[1]),
                                     static_cast<float>(state.position_mm[2])) /
                    1000.0f;
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    std::string error;
    EXPECT_TRUE(session->ProbeBodySpawn(at + Luminumbra::Vec3(0.0f, 1.8f * 0.95f, 0.0f), error))
        << error;
    // A body inside the resident is still refused.
    EXPECT_FALSE(session->ProbeBodySpawn(Support::StandingEye(*session, feet.x, feet.z), error));
    EXPECT_EQ(error, body::kBlockedClearance);
}

TEST_F(ResidentWorldTest, MidWalkSaveAndJoinResumeTheSameRoutine) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto pause = session->PlacedResidents().front().idle_left;
    for (unsigned i = 0; i < pause + 5; ++i)
        ASSERT_TRUE(Tick());
    const auto walking = Snapshot();
    ASSERT_GT(walking.front().progress, 0u);
    const auto save = root.path() / "midwalk";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true)) << session->GetWorldOpenError();
    SessionPlayers reader;
    auto loaded = Fresh(reader);
    ASSERT_NO_FATAL_FAILURE(BindOwners(*loaded, save));
    ASSERT_TRUE(loaded->LoadWorldStateFrom(save)) << loaded->GetWorldOpenError();
    EXPECT_TRUE(std::ranges::equal(loaded->PlacedResidents(), walking));
    RuntimeCheckpointReport report;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string bytes;
    ASSERT_TRUE(captured->Encode(bytes, report)) << report.error;
    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(bytes, Fresh(joined), root.path(), report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    EXPECT_TRUE(std::ranges::equal(copy->session().PlacedResidents(), walking));
    for (int tick = 0; tick < 40; ++tick) {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        EXPECT_TRUE(std::ranges::equal(copy->session().PlacedResidents(), Snapshot()));
    }
    EXPECT_EQ(WorldHash(*session, players), WorldHash(copy->session(), joined));

    auto data = nlohmann::json::parse(Support::ReadClockTestFile(table));
    data["residents"].front()["pack"] = "unknown";
    std::ofstream(table) << data;
    SessionPlayers other;
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Fresh(other), root.path(), report));
    SessionPlayers wrong;
    auto mismatch = Fresh(wrong);
    ASSERT_NO_FATAL_FAILURE(BindOwners(*mismatch, save));
    EXPECT_FALSE(mismatch->LoadWorldStateFrom(save));
    EXPECT_NE(mismatch->GetWorldOpenError().find(Residents::kComponent), std::string::npos);
}

TEST_F(ResidentWorldTest, AWorldSavedBeforeTheTablePopulatesWhenPlayed) {
    const Support::HeadlessRoot old;
    SessionPlayers original;
    auto before = FoliageSource(old, original);
    ASSERT_TRUE(session->PlacedResidents().empty());
    EXPECT_EQ(WorldHash(*before, original), WorldHash(*session, players));
    const auto save = old.path() / "old";
    ASSERT_TRUE(before->SaveWorldStateTo(save, nullptr, true)) << before->GetWorldOpenError();
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    ASSERT_NO_FATAL_FAILURE(Enter());
}

TEST_F(ResidentWorldTest, IncompleteUnknownAndImpossibleRecordsAreRefusedBeforePublication) {
    ASSERT_NO_FATAL_FAILURE(Enter());
    const auto original = Snapshot();
    const auto& codecs = session->RegisteredComponents();
    std::string bytes, error;
    ASSERT_TRUE(
        codecs.Encode(session->GetRegistry(), Luminumbra::ComponentScope::Required, bytes, error))
        << error;
    std::vector<Luminumbra::ComponentBlock> blocks;
    ASSERT_TRUE(Luminumbra::DecodeComponentBlocks(bytes, blocks, error)) << error;
    const auto block =
        std::ranges::find(blocks, Residents::kComponent, &Luminumbra::ComponentBlock::id);
    ASSERT_NE(block, blocks.end());
    ASSERT_TRUE(block->required);
    ASSERT_EQ(block->records.size(), 2u);
    // Only one resident's pause changes, at the same simulation tick.
    const auto hash = WorldHash(*session, players);
    const auto codec =
        std::ranges::find(codecs.codecs(), Residents::kComponent, &Luminumbra::ComponentCodec::id);
    ASSERT_NE(codec, codecs.codecs().end());
    auto changed = block->records;
    --changed.front().bytes.at(28);
    ASSERT_NE(codec->validate_with_state, nullptr);
    ASSERT_TRUE(codec->validate_with_state(codec->state, changed, error));
    codec->decode(codec->state, session->GetRegistry(), changed);
    EXPECT_NE(WorldHash(*session, players), hash);
    codec->decode(codec->state, session->GetRegistry(), block->records);
    EXPECT_EQ(WorldHash(*session, players), hash);

    auto bad = *block;
    const auto refused = [&](auto change) {
        bad = *block;
        change(bad);
        std::vector<Luminumbra::ComponentBlock> input{bad};
        EXPECT_FALSE(codecs.Admit(input, error));
        EXPECT_EQ(Snapshot(), original);
    };
    refused([](auto& b) { ++b.version; });
    refused([](auto& b) { b.records.pop_back(); });
    refused([](auto& b) { ++b.records.back().entity; });
    refused([](auto& b) { b.records.front().bytes.pop_back(); });
    refused([](auto& b) { b.records.front().bytes.front() ^= 1; });
    refused([](auto& b) { b.records.front().bytes.at(8) ^= 1; });
    refused([](auto& b) { b.records.front().bytes.at(24) = static_cast<char>(255); });
    refused([](auto& b) { b.records.front().bytes.back() = 2; });

    const auto save = root.path() / "bad";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    *block = bad;
    ASSERT_TRUE(Luminumbra::Persistence::WorldSaveService::write_member_bytes(
        save,
        Luminumbra::Persistence::kComponentStatePath,
        Luminumbra::EncodeComponentBlocks(blocks)));
    SessionPlayers reader;
    auto loaded = Fresh(reader);
    ASSERT_NO_FATAL_FAILURE(BindOwners(*loaded, save));
    EXPECT_FALSE(loaded->LoadWorldStateFrom(save));
    EXPECT_NE(loaded->GetWorldOpenError().find(Residents::kComponent), std::string::npos)
        << loaded->GetWorldOpenError();
}

TEST_F(ResidentWorldTest, UnknownFieldsUnsafePacksAndOversizeTablesFailRegistration) {
    const auto data = nlohmann::json::parse(Support::ReadClockTestFile(table));
    const auto refused = [&](auto change) {
        auto changed = data;
        change(changed);
        std::ofstream(table) << changed;
        GameSession game;
        game.SetRootPath(root.root_string());
        std::string error;
        EXPECT_FALSE(game.RegisterPlayModules(error));
        EXPECT_NE(error.find(Residents::kPath), std::string::npos);
    };
    refused([](auto& d) { d["unknown"] = true; });
    refused([](auto& d) { d["residents"].front()["pack"] = "../player"; });
    refused([](auto& d) { d["residents"].back()["id"] = 1; });
    refused([](auto& d) { d["residents"].back()["walk_ticks"] = 0; });
    refused([](auto& d) {
        auto& rows = d["residents"];
        while (rows.size() <= Residents::kMaxResidents)
            rows.push_back(nlohmann::json(rows.front()));
    });
}

struct Host {
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    std::unique_ptr<RuntimeCheckpointSource> source;
    std::unique_ptr<SessionJoinHost> join;
    Trace trace;
    std::vector<SessionEvent> events;

    // A pond, an object and one player that keeps walking and dropping things.
    void Start(std::unique_ptr<GameSession> world) {
        session = std::move(world);
        session->SetReplicatedSimulationAnchors({});
        auto chunk = Support::SchedulerChunk(0, 32);
        chunk->sdf_data.front() = 2.5f;
        chunk->mark_voxel_data_dirty();
        ASSERT_TRUE(session->GetWorldSystem()->adopt_streamed_chunk(chunk));
        ASSERT_NE(session->SpawnGroundObject(7, Luminumbra::Vec3{320, 160, 320}, 0, 0), 0u);
        SessionTickRecord first;
        first.tick = session->GetSimulationTickCount() + 1;
        first.events.push_back(
            Support::Arrival(kOwn, Support::StandingEye(*session, 100.0f, 100.0f)));
        ASSERT_TRUE(players.Apply(*session, avatars, first));
        source = std::make_unique<RuntimeCheckpointSource>(*session);
        SessionJoinHostConfig config;
        config.fingerprint = kFingerprint;
        config.completed_tick = session->GetSimulationTickCount();
        config.first_player = kFirstGuest;
        config.host_players = 2;
        join = std::make_unique<SessionJoinHost>(
            config,
            SessionJoinHostHooks{
                .checkpoint = [this](JoinCheckpoint& out) { return source->Poll(out); },
                .spawn =
                    [this](std::uint64_t player, std::vector<std::uint8_t>& spawn) {
                        const auto eye = Support::StandingEye(
                            *session,
                            100.0f + 4.0f * static_cast<float>(player - kFirstGuest + 1),
                            104.0f);
                        std::string refused;
                        if (!session->ProbeBodySpawn(eye, refused))
                            return false;
                        spawn = Support::Arrival(player, eye).spawn;
                        return true;
                    }});
    }

    void Step() {
        join->Poll();
        std::vector<SessionInput> local{
            {kOwn, Support::WalkBytes(*session, SessionBodyKey(kOwn), 0.8f, 0.3f)}};
        if (session->GetSimulationTickCount() % 16 == 0)
            local.push_back({Luminumbra::world::kSessionCommandPlayer,
                             Luminumbra::world::EncodeSessionCommand(
                                 "test.drop",
                                 Luminumbra::Commands::Permission::Modify,
                                 Luminumbra::Commands::EntryPoint::Headless)});
        const auto& record = join->BeginTick(local);
        events.insert(events.end(), record.events.begin(), record.events.end());
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        std::optional<std::uint64_t> hash;
        if (record.tick % 4 == 0)
            hash = trace[record.tick] = WorldHash(*session, players);
        join->EndTick(hash);
    }
    int Count(SessionEventKind kind) const {
        return static_cast<int>(std::ranges::count(events, kind, &SessionEvent::kind));
    }
};

struct Joiner {
    // Outlives the world, whose module state points into it.
    std::shared_ptr<SessionPlayers> players = std::make_shared<SessionPlayers>();
    std::unique_ptr<RestoredCheckpointWorld> world;
    std::unique_ptr<SessionJoinClient> join;
    std::string error;
    Trace trace;
    int restores = 0;

    void Start(std::shared_ptr<ILockstepTransport> link,
               const std::function<std::unique_ptr<GameSession>()>& fresh,
               const std::filesystem::path& scratch,
               std::optional<SessionResume> resume = std::nullopt) {
        SessionJoinClientConfig config;
        config.fingerprint = kFingerprint;
        config.resume = resume;
        join = std::make_unique<SessionJoinClient>(
            std::move(link),
            config,
            SessionJoinClientHooks{
                .restore =
                    [this, fresh, scratch](std::uint64_t tick, const std::string& bytes) {
                        ++restores;
                        RuntimeCheckpointReport report;
                        world = RuntimeCheckpoint::Restore(bytes, fresh(), scratch, report);
                        error = report.error;
                        return world && report.tick == tick &&
                                       players->BindRestored(world->session(), error)
                                   ? JoinWork::Ready
                                   : JoinWork::Failed;
                    },
                .apply =
                    [this](const SessionTickRecord& record,
                           bool verify,
                           std::optional<std::uint64_t>& hash) {
                        if (!Support::AdvanceSession(
                                world->session(), world->avatars(), *players, record))
                            return false;
                        if (verify)
                            hash = trace[record.tick] = WorldHash(world->session(), *players);
                        return true;
                    }});
    }
    void Step() {
        join->Poll();
        if (active())
            (void)join->SendInput(
                Support::WalkBytes(world->session(), SessionBodyKey(join->player()), -0.2f, 1.0f));
    }
    bool active() const {
        return join->phase() == SessionJoinPhase::Active;
    }
};

void ExpectSameTrace(const Trace& host, const Trace& joined) {
    std::size_t compared = 0;
    for (const auto& [tick, hash] : joined) {
        if (const auto found = host.find(tick); found != host.end()) {
            EXPECT_EQ(hash, found->second) << "tick " << tick;
            ++compared;
        }
    }
    EXPECT_GT(compared, 5u);
}

namespace Plants = luminumbra::foliage;
namespace Components = Luminumbra::Components;

void ChangePlants(GameSession& session, std::uint64_t tick) {
    auto& registry = session.GetRegistry();
    if (tick == 1) {
        session.SetReplicatedSimulationAnchors({});
        session.PinActiveRegion({0, 0}, true);
        session.PinActiveRegion({1, 0}, true);
    }
    if (tick == 2) {
        const auto spring = Support::ClockTestPlant(registry, {511, 20, 8});
        registry.emplace<Components::SoilFeederComponent>(spring);
        registry.emplace<Components::WaterSourceComponent>(spring).output = 16000;
    }
    if (tick % 24 == 3) {
        const auto seed = Plants::PlantSeed(registry, {24, 20, 8}, {}, 0, tick - 1);
        ASSERT_TRUE(registry.valid(seed));
        registry.emplace<Components::SoilFeederComponent>(seed);
        registry.patch<Components::PlantGrowthComponent>(seed, [](auto& growth) {
            growth.stage = static_cast<std::uint8_t>(Components::PlantStage::Mature);
        });
    }
    if (tick % 24 == 16) {
        Plants::FarmingController farm;
        const auto plants =
            registry.view<const Components::PlantTag, const Components::SoilFeederComponent>(
                entt::exclude<Components::WaterSourceComponent>);
        ASSERT_NE(plants.begin(), plants.end());
        const auto target = *plants.begin();
        ASSERT_TRUE(farm.Harvest(registry, target).harvestable);
        ASSERT_FALSE(registry.valid(target));
    }
    if (tick == 20) {
        const auto infected = Support::ClockTestPlant(registry, {32, 20, 8});
        auto& health = registry.emplace<Components::PlantHealthComponent>(infected);
        health.state = static_cast<std::uint8_t>(Components::PlantDiseaseState::Infected);
        health.resistance = 0;
        health.infected_ticks = Plants::kSickTicks - 1;
    }
    if (tick == 42) {
        const auto burning = Support::ClockTestPlant(registry, {48, 20, 8});
        auto& fuel = registry.emplace<Components::CombustibleComponent>(burning);
        fuel.set_state(Components::BurnState::Burning);
        fuel.burn_ticks_remaining = 3;
    }
}

void CompareFoliage(Host& kept, Host& rebuilt) {
    std::string mismatch;
    ASSERT_TRUE(kept.session->SameFoliageIndexes(*rebuilt.session, &mismatch)) << mismatch;
    EXPECT_EQ(kept.session->GetFieldPages().serialize(),
              rebuilt.session->GetFieldPages().serialize());
    EXPECT_EQ(WorldHash(*kept.session, kept.players), WorldHash(*rebuilt.session, rebuilt.players));
}

TEST_F(SessionJoinWorldTest, FoliageSourceSavesItsCanonicalGeneration) {
    Host source;
    source.session = FoliageSource(root, source.players);
    for (std::uint64_t tick = 1; tick <= 2; ++tick) {
        ASSERT_NO_FATAL_FAILURE(ChangePlants(*source.session, tick));
        SessionTickRecord record;
        record.tick = tick;
        ASSERT_TRUE(
            Support::AdvanceSession(*source.session, source.avatars, source.players, record));
    }
    ASSERT_GT(source.session->GetFoliageMoisture({511, 20, 8}), 0);
    ASSERT_TRUE(source.session->SaveWorldState()) << source.session->GetWorldOpenError();
    SessionPlayers players;
    auto restored = Fresh(players);
    ASSERT_TRUE(restored->LoadWorldStateFrom(source.session->GetWorldSaveDir()))
        << restored->GetWorldOpenError();
    EXPECT_EQ(restored->GetSimulationTickCount(), 2u);
    EXPECT_EQ(restored->GetFieldPages().serialize(), source.session->GetFieldPages().serialize());
    EXPECT_EQ(restored->ComputePlantSubHash(), source.session->ComputePlantSubHash());
}

TEST_F(SessionJoinWorldTest, FoliageMatchesFullRebuildThroughUnloadReloadAndJoin) {
    const auto save = root.path() / "planted";
    {
        const Support::HeadlessRoot reference_root;
        Host kept, rebuilt;
        kept.session = FoliageSource(root, kept.players);
        rebuilt.session = FoliageSource(reference_root, rebuilt.players);
        ASSERT_FALSE(kept.session->GetMetadata().worldId.empty());
        ASSERT_FALSE(rebuilt.session->GetMetadata().worldId.empty());
        ASSERT_FALSE(kept.session->GetWorldSaveDir().empty());
        ASSERT_FALSE(rebuilt.session->GetWorldSaveDir().empty());
        ASSERT_NE(kept.session->GetWorldSaveDir().string(),
                  rebuilt.session->GetWorldSaveDir().string());
        rebuilt.session->RebuildFoliageEachTickForTesting();
        for (std::uint64_t tick = 1; tick <= 144; ++tick) {
            SCOPED_TRACE(tick);
            for (auto* world : {&kept, &rebuilt}) {
                ASSERT_NO_FATAL_FAILURE(ChangePlants(*world->session, tick));
                SessionTickRecord record;
                record.tick = tick;
                ASSERT_TRUE(Support::AdvanceSession(
                    *world->session, world->avatars, world->players, record));
            }
            ASSERT_NO_FATAL_FAILURE(CompareFoliage(kept, rebuilt));
        }
        const auto& live = kept.session->GetRegistry();
        const auto fuels = live.view<const Components::CombustibleComponent>();
        const auto sick = live.view<const Components::PlantHealthComponent>();
        ASSERT_EQ(fuels.size(), 1u);
        ASSERT_EQ(sick.size(), 1u);
        EXPECT_TRUE(Plants::PlantStandsDead(live, fuels.front()));
        EXPECT_TRUE(Plants::PlantStandsDead(live, sick.front()));
        EXPECT_GT(kept.session->GetFoliageMoisture({512, 20, 8}), 0);
        EXPECT_LT(kept.session->GetFoliageIndexWork().flattened_pages,
                  rebuilt.session->GetFoliageIndexWork().flattened_pages);
        const auto reference = root.path() / "reference";
        ASSERT_TRUE(kept.session->SaveWorldStateTo(save)) << kept.session->GetWorldOpenError();
        ASSERT_TRUE(rebuilt.session->SaveWorldStateTo(reference))
            << rebuilt.session->GetWorldOpenError();
        using Save = Luminumbra::Persistence::WorldSaveService;
        const auto members = std::to_array(
            {&Save::plant_entities_path, &Save::field_pages_path, &Save::active_regions_path});
        for (const auto member : members) {
            const auto bytes = Support::ReadClockTestFile(member(save));
            ASSERT_FALSE(bytes.empty()) << member(save).filename().string();
            EXPECT_EQ(bytes, Support::ReadClockTestFile(member(reference)));
        }
    }

    // Both sessions have been destroyed. Load the same disk generation into fresh
    // hosts, then feed the real join host's records to both on every fixed tick.
    Host kept, rebuilt;
    for (auto* world : {&kept, &rebuilt}) {
        auto loaded = Fresh(world->players);
        ASSERT_TRUE(loaded->LoadWorldStateFrom(save)) << loaded->GetWorldOpenError();
        ASSERT_EQ(loaded->GetSimulationTickCount(), 144u);
        ASSERT_EQ(loaded->GetFoliageIndexWork(), GameSession::FoliageIndexWork{});
        if (world == &rebuilt) {
            loaded->RebuildFoliageEachTickForTesting();
        }
        ASSERT_NO_FATAL_FAILURE(world->Start(std::move(loaded)));
    }
    auto link = std::make_shared<Support::LinkState>();
    Joiner guest;
    guest.Start(
        std::make_shared<Support::LinkEnd>(link, 1),
        [&] {
            auto receiver = Fresh(*guest.players);
            receiver->RebuildFoliageEachTickForTesting();
            return receiver;
        },
        root.path());
    ASSERT_TRUE(kept.join->AddConnection(std::make_shared<Support::LinkEnd>(link, 0)));
    int active_ticks = 0;
    for (int step = 0; step < 900 && active_ticks < 64; ++step) {
        SCOPED_TRACE(step);
        kept.join->Poll();
        const auto& record = kept.join->BeginTick();
        for (auto* world : {&kept, &rebuilt}) {
            ASSERT_TRUE(
                Support::AdvanceSession(*world->session, world->avatars, world->players, record));
        }
        ASSERT_NO_FATAL_FAILURE(CompareFoliage(kept, rebuilt));
        const auto hash = WorldHash(*kept.session, kept.players);
        kept.trace.emplace(record.tick, hash);
        kept.join->EndTick(hash);
        link->Advance();
        guest.Step();
        if (guest.active()) {
            ++active_ticks;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ASSERT_EQ(active_ticks, 64) << guest.error << DescribeSessionJoinRefusal(guest.join->refusal());
    ASSERT_GT(guest.restores, 0);
    ASSERT_TRUE(guest.world);
    EXPECT_GT(guest.world->session().GetFoliageIndexWork().flattened_pages, 0u);
    ExpectSameTrace(kept.trace, guest.trace);
}

TEST_F(SessionJoinWorldTest, ACheckpointReportAppearsOnlyOnceItsEncodingHasFinished) {
    Host host;
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
    for (int i = 0; i < 5; ++i)
        ASSERT_NO_FATAL_FAILURE(host.Step());
    JoinCheckpoint checkpoint;
    auto work = JoinWork::Pending;
    for (int polls = 0; polls < 20000 && work == JoinWork::Pending; ++polls) {
        work = host.source->Poll(checkpoint);
        if (work != JoinWork::Pending)
            break;
        // The worker may still be writing. Nothing of it can be visible, or a reader that sees
        // a tick would take the size fields that follow it as final.
        EXPECT_EQ(host.source->report().tick, 0u);
        EXPECT_EQ(host.source->report().transfer_bytes, 0u);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(work, JoinWork::Ready);
    const auto& report = host.source->report();
    EXPECT_TRUE(report.error.empty()) << report.error;
    EXPECT_EQ(report.tick, checkpoint.tick);
    EXPECT_GT(report.chunks, 0u);
    EXPECT_GT(report.captured_bytes, 0u);
    ASSERT_NE(checkpoint.bytes, nullptr);
    EXPECT_EQ(report.transfer_bytes, checkpoint.bytes->size());
}

TEST_F(SessionJoinWorldTest, FirstPlayersJoinAWetEditedWorldThatKeepsRunning) {
    Host host;
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
    for (int i = 0; i < 20; ++i)
        ASSERT_NO_FATAL_FAILURE(host.Step());
    std::vector<std::shared_ptr<Support::LinkState>> links;
    std::vector<std::unique_ptr<Joiner>> joiners;
    for (std::uint64_t i = 0; i < 2; ++i) {
        auto& link = links.emplace_back(std::make_shared<Support::LinkState>());
        link->faults = {.latency = 1, .jitter = 2, .seed = i + 1};
        auto& joiner = *joiners.emplace_back(std::make_unique<Joiner>());
        joiner.Start(
            std::make_shared<Support::LinkEnd>(link, 1),
            [this, &joiner] { return Fresh(*joiner.players); },
            root.path());
        ASSERT_TRUE(host.join->AddConnection(std::make_shared<Support::LinkEnd>(link, 0)));
    }
    const auto steps = [&](int count, const auto& done) {
        for (int i = 0; i < count && !done(); ++i) {
            const auto before = host.session->GetSimulationTickCount();
            ASSERT_NO_FATAL_FAILURE(host.Step());
            ASSERT_EQ(host.session->GetSimulationTickCount(), before + 1);
            for (auto& link : links)
                link->Advance();
            for (auto& joiner : joiners)
                joiner->Step();
            // Gives the encoder time. The host does not wait for it.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    const auto never = [] {
        return false;
    };
    ASSERT_NO_FATAL_FAILURE(
        steps(5000, [&] { return joiners[0]->active() && joiners[1]->active(); }));
    for (const auto& joiner : joiners)
        ASSERT_TRUE(joiner->active())
            << joiner->error << DescribeSessionJoinRefusal(joiner->join->refusal());
    ASSERT_NO_FATAL_FAILURE(steps(80, never));
    EXPECT_EQ(host.Count(SessionEventKind::Activate), 2);
    EXPECT_EQ(host.avatars.size(), 3u);
    for (const auto& joiner : joiners)
        ExpectSameTrace(host.trace, joiner->trace);

    // The first one leaves. Everyone renumbers the avatars alike.
    joiners[0]->join->Leave();
    ASSERT_NO_FATAL_FAILURE(steps(80, never));
    EXPECT_EQ(host.Count(SessionEventKind::Depart), 1);
    EXPECT_EQ(host.avatars.size(), 2u);
    ASSERT_TRUE(joiners[1]->active());
    ExpectSameTrace(host.trace, joiners[1]->trace);
    EXPECT_GE(joiners[1]->trace.rbegin()->first + 16, host.trace.rbegin()->first);
}

// A player is lost and comes back twice: once with the world it had, once with nothing.
TEST_F(SessionJoinWorldTest, ReturningPlayerGetsItsAvatarBack) {
    Host host;
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
    std::shared_ptr<Support::LinkState> link;
    std::unique_ptr<Joiner> joiner;
    const auto connect = [&](std::unique_ptr<Joiner> next, std::optional<SessionResume> resume) {
        joiner = std::move(next);
        link = std::make_shared<Support::LinkState>();
        joiner->Start(
            std::make_shared<Support::LinkEnd>(link, 1),
            [this, players = joiner->players] { return Fresh(*players); },
            root.path(),
            resume);
        ASSERT_TRUE(host.join->AddConnection(std::make_shared<Support::LinkEnd>(link, 0)));
    };
    const auto steps = [&](int count, const auto& done) {
        for (int i = 0; i < count && !done(); ++i) {
            ASSERT_NO_FATAL_FAILURE(host.Step());
            link->Advance();
            joiner->Step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    const auto never = [] {
        return false;
    };
    const auto active = [&] {
        return joiner->active();
    };
    ASSERT_NO_FATAL_FAILURE(connect(std::make_unique<Joiner>(), std::nullopt));
    ASSERT_NO_FATAL_FAILURE(steps(5000, active));
    ASSERT_TRUE(joiner->active()) << joiner->error;
    ASSERT_NO_FATAL_FAILURE(steps(40, never));

    for (const bool keeps_world : {true, false}) {
        SCOPED_TRACE(keeps_world);
        link->open[1] = false;
        ASSERT_NO_FATAL_FAILURE(steps(40, never));
        ASSERT_EQ(host.avatars.size(), 2u);
        ASSERT_NE(host.players.roster().Find(kFirstGuest), nullptr);
        EXPECT_TRUE(host.players.roster().Find(kFirstGuest)->suspended);
        const auto* body = host.session->BodyRoster().Find(SessionBodyKey(kFirstGuest));
        ASSERT_NE(body, nullptr) << "it waits with the same key and generation";
        const auto waiting = body->ledger.state().position_mm;
        ASSERT_NO_FATAL_FAILURE(steps(10, never));
        EXPECT_EQ(host.session->BodyRoster()
                      .Find(SessionBodyKey(kFirstGuest))
                      ->ledger.state()
                      .position_mm,
                  waiting);
        auto resume = joiner->join->resume();
        if (!resume)
            FAIL() << "the lost player kept no place to return to";
        auto next = std::make_unique<Joiner>();
        if (keeps_world) {
            next->world = std::move(joiner->world);
            next->players = joiner->players;
        } else {
            resume->completed_tick = resume->completed_hash = 0;
        }
        ASSERT_NO_FATAL_FAILURE(connect(std::move(next), resume));
        ASSERT_NO_FATAL_FAILURE(steps(5000, active));
        ASSERT_TRUE(joiner->active())
            << joiner->error << DescribeSessionJoinRefusal(joiner->join->refusal());
        ASSERT_NO_FATAL_FAILURE(steps(40, never));
        EXPECT_EQ(joiner->restores, keeps_world ? 0 : 1);
        EXPECT_EQ(joiner->join->player(), kFirstGuest);
        EXPECT_FALSE(host.players.roster().Find(kFirstGuest)->suspended);
        const auto* resumed = host.session->BodyRoster().Find(SessionBodyKey(kFirstGuest));
        ASSERT_NE(resumed, nullptr);
        EXPECT_EQ(resumed->ledger.state().session_epoch,
                  host.players.roster().Find(kFirstGuest)->epoch);
        EXPECT_NE(resumed->ledger.state().position_mm, waiting) << "its input counts again";
        EXPECT_EQ(host.avatars.size(), 2u);
        ExpectSameTrace(host.trace, joiner->trace);
        EXPECT_GE(joiner->trace.rbegin()->first + 16, host.trace.rbegin()->first);
    }
    EXPECT_EQ(host.Count(SessionEventKind::Activate), 1);
    EXPECT_EQ(host.Count(SessionEventKind::Suspend), 2);
    EXPECT_EQ(host.Count(SessionEventKind::Resume), 2);
    EXPECT_EQ(host.Count(SessionEventKind::Depart), 0);
}

void WriteTrace(const Trace& trace, const std::string& path) {
    std::ofstream out(path + ".part");
    for (const auto& [tick, hash] : trace)
        out << tick << ' ' << hash << '\n';
    out.close();
    std::filesystem::rename(path + ".part", path);
}

// Runs over real sockets. session_join_process.py gives each process a role through
// join.role: "host", "join PORT" or "abort PORT". Without the file, one process has both.
TEST_F(SessionJoinWorldTest, JoinsOverTcp) {
    using namespace std::chrono_literals;
    std::string role = "both";
    int port = 0;
    if (std::ifstream file("join.role"); file)
        file >> role >> port;
    const auto deadline = std::chrono::steady_clock::now() + 100s;
    const bool hosts = role == "both" || role == "host";
    Host host;
    TcpListener listener;
    if (hosts) {
        ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
        ASSERT_TRUE(listener.Listen(0, 8, "127.0.0.1"));
        port = listener.port();
        if (role == "host") {
            std::ofstream("port.part") << port;
            std::filesystem::rename("port.part", "port.txt");
        }
    }
    Joiner joiner;
    if (role != "host") {
        auto link = std::make_shared<TcpTransport>();
        ASSERT_TRUE(link->Connect("127.0.0.1", static_cast<std::uint16_t>(port), 5000));
        joiner.Start(
            link,
            [&] {
                // The process dies here, in the middle of its join.
                if (role == "abort")
                    std::_Exit(0);
                return Fresh(*joiner.players);
            },
            root.path());
    }
    std::uint64_t joined_at = 0;
    bool done = false;
    while (!done && std::chrono::steady_clock::now() < deadline) {
        if (hosts) {
            while (auto accepted = listener.AcceptOne()) {
                std::shared_ptr<ILockstepTransport> link = std::move(accepted);
                if (!host.join->AddConnection(link))
                    link->Close();
            }
            ASSERT_NO_FATAL_FAILURE(host.Step());
            done = role == "host" && std::filesystem::exists("finish");
        }
        if (role != "host") {
            joiner.Step();
            ASSERT_NE(joiner.join->phase(), SessionJoinPhase::Failed)
                << joiner.error << DescribeSessionJoinRefusal(joiner.join->refusal());
            if (joiner.active() && joined_at == 0)
                joined_at = joiner.join->completed_tick();
            done = joined_at != 0 && joiner.join->completed_tick() >= joined_at + 60;
        }
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(done) << "out of time as " << role;
    if (role != "host") {
        joiner.join->Leave();
        while (joiner.join->phase() != SessionJoinPhase::Failed &&
               std::chrono::steady_clock::now() < deadline) {
            if (hosts) {
                ASSERT_NO_FATAL_FAILURE(host.Step());
            }
            joiner.Step();
            std::this_thread::sleep_for(5ms);
        }
        if (role == "join")
            WriteTrace(joiner.trace, "joined.txt");
    }
    if (role == "both")
        ExpectSameTrace(host.trace, joiner.trace);
    if (hosts) {
        // Loopback delivery of the last Leave is not instant.
        for (int i = 0; i < 400 && host.avatars.size() != 1; ++i) {
            ASSERT_NO_FATAL_FAILURE(host.Step());
            std::this_thread::sleep_for(5ms);
        }
        EXPECT_EQ(host.avatars.size(), 1u);
        EXPECT_EQ(host.Count(SessionEventKind::Activate), host.Count(SessionEventKind::Depart));
        if (role == "host") {
            WriteTrace(host.trace, "host.txt");
            std::ofstream("activations.txt") << host.Count(SessionEventKind::Activate);
        }
    }
}
} // namespace
