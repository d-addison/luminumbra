// Body A exit course on the shipped roster, for a player and an NPC.
//
// Red: remove a station, skip an angular or relative sweep, let a body sink or
// drift, or drop state on reopen. Green: no crossing, at most 2 mm penetration
// and idle drift, progress within two ticks, and the same final state when the
// owners, obstacles and commands are visited in reverse and reopened from bytes.

#include "../support/BodyCourse.h"
#include "luminumbra_client/player/BodySounds.h"

#include <gtest/gtest.h>

#include <map>
#include <set>

namespace {
using namespace body_course;

constexpr double kPenetrationMm = -2.0;
constexpr std::int64_t kDriftMm = 2;

SweepCandidate Floor(std::int64_t from = -4000, std::int64_t to = 40000, std::int64_t top = 0) {
    return Box(1, {0, top - 500, (from + to) / 2}, {2500, 500, (to - from) / 2});
}

struct Station {
    std::string name;
    int ticks;
    BodyState spawn;
    Course::Obstacles obstacles;
    std::function<BodyIntentV1(int)> command;
    std::function<void(const Course&, const BodyKey&, int)> check;
    std::optional<float> water;
};

std::vector<Station> Stations(const Reference& ref) {
    const auto walk = [](int) {
        return Forward();
    };
    const auto sprint = [](int) {
        return Forward(true);
    };
    std::vector<Station> all;

    all.push_back({"idle",
                   122,
                   Standing(),
                   [](std::uint64_t) { return std::vector{Floor()}; },
                   [](int) { return BodyIntentV1{}; },
                   [start = std::map<BodyKind, BodyState>()](
                       const Course& c, const BodyKey& key, int tick) mutable {
                       if (tick <= 2) {
                           start[key.kind] = c.state(key);
                           return;
                       }
                       for (std::size_t axis = 0; axis < 3; ++axis)
                           EXPECT_LE(std::abs(c.state(key).position_mm[axis] -
                                              start[key.kind].position_mm[axis]),
                                     kDriftMm);
                       EXPECT_EQ(c.state(key).support.kind, SupportKind::Rigid);
                   },
                   {}});

    all.push_back({"flat",
                   60,
                   Standing(),
                   [](std::uint64_t) { return std::vector{Floor()}; },
                   sprint,
                   [&ref](const Course& c, const BodyKey& key, int tick) {
                       EXPECT_EQ(c.state(key).velocity_mm_s[2],
                                 Accelerated(ref.sprint, tick, ref.accel));
                   },
                   {}});

    all.push_back({"stairs",
                   90,
                   Standing(),
                   [](std::uint64_t) {
                       std::vector items{Floor()};
                       for (std::uint32_t i = 0; i < 5; ++i)
                           items.push_back(Box(
                               10 + i, {0, 100 + 200 * i, 11500 + 400 * i}, {2500, 100, 10000}));
                       return items;
                   },
                   walk,
                   [](const Course& c, const BodyKey& key, int tick) {
                       if (tick == 90) {
                           EXPECT_NEAR(static_cast<double>(c.state(key).position_mm[1]), 1000, 8);
                       }
                   },
                   {}});

    all.push_back({"slope",
                   60,
                   Standing(),
                   [](std::uint64_t) {
                       auto items = Ramp(1500, 12000, 3000);
                       items.push_back(Floor(-4000, 4000));
                       return items;
                   },
                   walk,
                   [](const Course& c, const BodyKey& key, int tick) {
                       EXPECT_GE(RampGap(c.local(key), c.entry(key).shapes, 1500, 12000, 3000),
                                 kPenetrationMm);
                       if (tick == 60) {
                           EXPECT_GT(c.state(key).position_mm[1], 500);
                           EXPECT_EQ(c.state(key).support.kind, SupportKind::Terrain);
                       }
                   },
                   {}});

    all.push_back({"platform",
                   60,
                   Standing(),
                   [](std::uint64_t tick) {
                       auto lift = Floor(-4000, 4000);
                       const auto t = static_cast<std::int64_t>(tick);
                       // Level for five ticks, so the body stands before it rises.
                       lift.origin_mm[1] += 20 * std::max<std::int64_t>(t - 6, 0);
                       lift.delta_mm[1] = t > 5 ? 20 : 0;
                       return std::vector{lift};
                   },
                   [](int) { return BodyIntentV1{}; },
                   [](const Course& c, const BodyKey& key, int tick) {
                       EXPECT_NEAR(static_cast<double>(c.state(key).position_mm[1]),
                                   20.0 * std::max(tick - 5, 0),
                                   4);
                   },
                   {}});

    // A 10 mm sheet across the lane, removed after tick 60.
    all.push_back({"wall",
                   62,
                   Standing(),
                   [](std::uint64_t tick) {
                       std::vector items{Floor()};
                       if (tick <= 60)
                           items.push_back(Box(2, {0, 1000, 5000}, {2500, 1000, 5}));
                       return items;
                   },
                   sprint,
                   [stop = std::map<BodyKind, std::int64_t>()](
                       const Course& c, const BodyKey& key, int tick) mutable {
                       const auto z = c.state(key).position_mm[2];
                       if (tick <= 60) {
                           EXPECT_LE(z, 5000 - 5 - 150 + 2) << "crossed the sheet";
                           stop[key.kind] = z;
                       }
                       if (tick == 60) {
                           EXPECT_GT(z, 4800);
                       }
                       if (tick == 62) {
                           EXPECT_GT(z, stop[key.kind] + 10)
                               << "no progress two ticks after removal";
                       }
                   },
                   {}});

    all.push_back(
        {"kerb",
         60,
         Standing(),
         [](std::uint64_t) { return std::vector{Floor(), Box(2, {0, 5, 2000}, {2500, 5, 300})}; },
         sprint,
         // The kerb is a small step: a sprint does not feel it.
         [&ref, last = std::map<BodyKind, std::int64_t>()](
             const Course& c, const BodyKey& key, int tick) mutable {
             const auto& body = c.state(key);
             EXPECT_GT(body.position_mm[2], last[key.kind]) << "stopped by a 10 mm kerb";
             last[key.kind] = body.position_mm[2];
             EXPECT_EQ(body.velocity_mm_s[2], Accelerated(ref.sprint, tick, ref.accel));
         },
         {}});

    all.push_back({"low roof",
                   90,
                   Standing(),
                   [](std::uint64_t) {
                       return std::vector{Floor(), Box(2, {0, 1500, 9000}, {2500, 200, 8000})};
                   },
                   // Crouch, enter, then ask to stand under the roof.
                   [](int tick) {
                       auto command = tick > 12 ? Forward() : BodyIntentV1{};
                       if (tick != 1 && tick != 75)
                           return command;
                       command.axes[4] = tick == 1 ? -32767 : 32767;
                       return Press(command, tick == 1 ? 1 : 2, verbs::kCore, verbs::kStanceStep);
                   },
                   [](const Course& c, const BodyKey& key, int tick) {
                       if (tick >= 75) {
                           EXPECT_GT(c.state(key).position_mm[2], 2000);
                           EXPECT_EQ(c.state(key).posture, 1) << "stood up into the roof";
                       }
                   },
                   {}});

    all.push_back(
        {"ledge",
         75,
         Standing(),
         [](std::uint64_t) {
             auto below = Floor(3000, 40000, -1500);
             below.target.geometry = detail::SolidId({2, 1, 0}, 0);
             return std::vector{Floor(-4000, 3000), below};
         },
         walk,
         [airborne = std::set<BodyKind>()](const Course& c, const BodyKey& key, int tick) mutable {
             if (c.state(key).support.kind == SupportKind::None)
                 airborne.insert(key.kind);
             if (tick != 75)
                 return;
             EXPECT_TRUE(airborne.contains(key.kind));
             EXPECT_EQ(c.state(key).support.kind, SupportKind::Rigid);
             EXPECT_NEAR(static_cast<double>(c.state(key).position_mm[1]), -1500, 8);
         },
         {}});

    auto over_water = Standing();
    over_water.position_mm[1] = 1500;
    over_water.support = {};
    all.push_back({"waterline",
                   240,
                   over_water,
                   [](std::uint64_t) { return std::vector{Floor(-4000, 40000, -6000)}; },
                   [](int) { return BodyIntentV1{}; },
                   [](const Course& c, const BodyKey& key, int tick) {
                       if (tick <= 210)
                           return;
                       EXPECT_EQ(c.state(key).medium, 2) << "floating is the swim medium";
                       EXPECT_GT(c.state(key).position_mm[1], -1800);
                       EXPECT_LT(c.state(key).position_mm[1], 0);
                   },
                   0.0f});

    // A bar turning about a hub beside the lane, three degrees a tick. Its clear
    // start and end poses in one tick do not excuse the arc between them.
    all.push_back({"rotating socket",
                   120,
                   Standing(),
                   [](std::uint64_t tick) {
                       auto bar = Box(2, {0, 1000, 2500}, {900, 900, 40});
                       bar.delta_yaw = 3 * 256;
                       bar.yaw = static_cast<std::int32_t>((tick - 1) * 3 * 256) % kYawUnitsPerTurn;
                       return std::vector{Floor(), bar};
                   },
                   walk,
                   [](const Course& c, const BodyKey& key, int) {
                       // The hub itself never moves, so its centre is a wall.
                       const auto s = c.local(key);
                       EXPECT_GE(std::hypot(static_cast<double>(s.position_mm[0]),
                                            static_cast<double>(s.position_mm[2] - 2500)),
                                 150 + 40 - 2);
                   },
                   {}});
    return all;
}

struct Outcome {
    std::uint64_t digest = 17;
    std::map<BodyKind, int> samples;
};

std::uint64_t Digest(const BodyState& state) {
    std::vector<std::uint8_t> bytes;
    EXPECT_TRUE(EncodeState(state, bytes).ok());
    return HashBytes(bytes);
}

Outcome RunStation(const Reference& ref, std::size_t index, bool again) {
    auto station = std::move(Stations(ref).at(index));
    Course course(CompilePolicy(ref.preset), station.spawn, station.obstacles, again);
    course.water_level = station.water;
    Outcome outcome;
    for (int tick = 1; tick <= station.ticks; ++tick) {
        course.step(station.command(tick));
        for (const auto& key : {kPlayer, kNpc}) {
            SCOPED_TRACE(testing::Message()
                         << ref.preset << " / " << station.name << " / "
                         << (key == kNpc ? "npc" : "player") << " tick " << tick);
            EXPECT_GE(course.gap(key), kPenetrationMm);
            station.check(course, key, tick);
            ++outcome.samples[key.kind];
            detail::fold(outcome.digest, Digest(course.state(key)));
        }
        const auto player = course.local(kPlayer), npc = course.local(kNpc);
        EXPECT_EQ(player.position_mm, npc.position_mm) << station.name << " tick " << tick;
        EXPECT_EQ(player.velocity_mm_s, npc.velocity_mm_s) << station.name << " tick " << tick;
        if (again && tick % 7 == 0)
            course.reopen();
        if (testing::Test::HasFailure())
            break;
    }
    return outcome;
}

TEST(BodyAQualification, Course) {
    const std::set<std::string> expected{"idle",
                                         "flat",
                                         "stairs",
                                         "slope",
                                         "platform",
                                         "wall",
                                         "kerb",
                                         "low roof",
                                         "ledge",
                                         "waterline",
                                         "rotating socket"};
    for (const auto& ref : kPresets) {
        const auto stations = Stations(ref);
        std::set<std::string> names;
        for (std::size_t i = 0; i < stations.size(); ++i) {
            names.insert(stations[i].name);
            const auto first = RunStation(ref, i, false);
            const auto again = RunStation(ref, i, true);
            ASSERT_FALSE(HasFailure()) << ref.preset << " / " << stations[i].name;
            EXPECT_EQ(first.samples.size(), 2u);
            for (const auto& [owner, count] : first.samples)
                EXPECT_EQ(count, stations[i].ticks) << static_cast<int>(owner);
            EXPECT_EQ(first.digest, again.digest)
                << ref.preset << " / " << stations[i].name << " depends on order or reopening";
        }
        EXPECT_EQ(names, expected);
    }
}

TEST(BodySoundCourse, RecordedSupportAndStrideBoundariesOwnTheContactTick) {
    const auto& ref = kPresets.front();
    for (const auto& station : Stations(ref)) {
        if (station.name != "stairs" && station.name != "slope" && station.name != "flat" &&
            station.name != "low roof" && station.name != "ledge")
            continue;
        SCOPED_TRACE(station.name);
        Course course(CompilePolicy(ref.preset), station.spawn, station.obstacles);
        std::vector<BodyState> recording{course.state()};
        for (int tick = 1; tick <= station.ticks; ++tick) {
            auto command = station.command(tick);
            if (station.name == "flat" && tick == 20)
                command = Press(command, 1, verbs::kCore, verbs::kJump);
            course.step(command);
            recording.push_back(course.state());
        }
        Luminumbra::Client::BodySoundTimeline timeline;
        int steps = 0, jumps = 0, landings = 0;
        const BodyState* previous = nullptr;
        for (const auto& state : recording) {
            const auto heard = timeline.Observe({&state, 1});
            int contacts = 0;
            for (const auto& event : heard.play) {
                EXPECT_EQ(event.id.tick, state.tick);
                EXPECT_EQ(event.position_mm, state.position_mm);
                if (event.id.kind == BodySoundKind::Jump)
                    ++jumps;
                if (event.id.kind == BodySoundKind::Land)
                    ++landings;
                if (event.id.kind != BodySoundKind::Footstep)
                    continue;
                EXPECT_NE(state.support.kind, SupportKind::None);
                EXPECT_EQ(event.id.detail, state.gait_phase / 32768);
                EXPECT_FALSE(BodySoundCue(event).empty());
                ++contacts;
                ++steps;
            }
            const bool touchdown = previous && previous->support.kind != SupportKind::None &&
                                   state.support.kind != SupportKind::None &&
                                   previous->gait_phase / 32768 != state.gait_phase / 32768;
            EXPECT_EQ(contacts, touchdown ? 1 : 0) << state.tick;
            EXPECT_TRUE(timeline.Observe({&state, 1}).play.empty());
            previous = &state;
        }
        EXPECT_GT(steps, 0);
        EXPECT_EQ(jumps, station.name == "flat" ? 1 : 0);
        if (station.name == "flat" || station.name == "ledge") {
            EXPECT_EQ(landings, 1);
        }
    }
}

TEST(BodyAQualification, CourseOpposingBodies) {
    for (const auto& ref : kPresets) {
        Course course(CompilePolicy(ref.preset), Standing(), [](std::uint64_t) {
            return std::vector{Box(1, {0, -500, 0}, {20000, 500, 20000})};
        });
        // One lane: the NPC faces the player from four metres away.
        for (auto& owner : course.registry.entries()) {
            auto state = owner.ledger.state();
            if (state.key != kNpc)
                continue;
            state.position_mm = {0, 2, 4000};
            state.yaw = kYawUnitsPerTurn / 2;
            owner.ledger = IntentLedger(state, course.policy->profile->verbs);
        }
        bool met = false;
        for (int tick = 1; tick <= 60; ++tick) {
            course.step(Forward(true));
            const auto& a = course.state(kPlayer).position_mm;
            const auto& b = course.state(kNpc).position_mm;
            EXPECT_GE(
                std::hypot(static_cast<double>(a[0] - b[0]), static_cast<double>(a[2] - b[2])),
                300 - 2)
                << ref.preset << " tick " << tick;
            EXPECT_LT(a[2], b[2]) << ref.preset << " bodies crossed at tick " << tick;
            met |= b[2] - a[2] < 320;
        }
        EXPECT_TRUE(met) << ref.preset;
    }
}

TEST(BodyAQualification, CourseDeniedActionLeavesLocomotionUnchanged) {
    const auto denied = CompilePolicy(
        "balanced",
        R"({"schema":"luminumbra.body_restriction.v1","id":"exit","deny":["ground.slide"]})");
    const auto floor = [](std::uint64_t) {
        return std::vector{Floor()};
    };
    Course pressed(denied, Standing(), floor);
    Course quiet(denied, Standing(), floor);
    Course allowed(CompilePolicy("balanced"), Standing(), floor);
    for (int tick = 1; tick <= 60; ++tick) {
        auto command = Forward(true);
        if (tick == 20)
            command =
                Press(command, 1, verbs::kModule, static_cast<std::uint8_t>(GroundVerb::Slide));
        pressed.step(command);
        allowed.step(command);
        quiet.step(Forward(true));
        for (const auto& key : {kPlayer, kNpc}) {
            EXPECT_EQ(pressed.state(key).position_mm, quiet.state(key).position_mm) << tick;
            EXPECT_EQ(pressed.state(key).action_id, 0u) << tick;
        }
    }
    EXPECT_NE(allowed.state().position_mm, quiet.state().position_mm)
        << "the same press must slide when it is allowed";
}
} // namespace
