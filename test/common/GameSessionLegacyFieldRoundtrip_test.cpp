#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/core/JobSystem.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>

namespace {

using Luminumbra::JobSystem;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::SessionWorldHash;
using Luminumbra::TestSupport::SessionWorldSubHashes;
using Luminumbra::world::GameSession;

struct LegacyFieldCase {
    bool weather_events;
    bool aether_state;
};

class LegacyFieldRoundtripTest : public ::testing::TestWithParam<LegacyFieldCase> {};

// A legacy world (active regions off) that has ticked must reload with the same
// wind, weather and Aether field state as the live session it was saved from.
TEST_P(LegacyFieldRoundtripTest, TickedSaveReloadsHashIdentical) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto configure = [&](GameSession& session) {
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(false);
        session.SetWeatherEventsEnabled(GetParam().weather_events);
        session.SetAetherStateEnabled(GetParam().aether_state);
    };
    GameSession original;
    GameSession reloaded;
    configure(original);
    configure(reloaded);
    ASSERT_TRUE(original.CreateWorld("Legacy fields", "1337", "default"));
    const double dt = original.GetSimulationClock().fixed_dt();
    constexpr int kTicks = 12;
    for (int i = 0; i < kTicks; ++i)
        ASSERT_EQ(original.TickSimulation(dt), 1u);
    ASSERT_EQ(original.GetSimulationTickCount(), static_cast<std::uint64_t>(kTicks));

    const auto before = SessionWorldSubHashes(original);
    const auto before_hash = SessionWorldHash(original);
    ASSERT_TRUE(original.SaveWorldState());
    ASSERT_TRUE(reloaded.LoadWorld(original.GetMetadata().worldId)) << reloaded.GetWorldOpenError();

    const auto after = SessionWorldSubHashes(reloaded);
    for (const char* component : {"wind", "weather", "aether"}) {
        EXPECT_EQ(after.at(component), before.at(component)) << component;
    }
    for (const char* component : {"chunk", "scents", "ecology", "plants"}) {
        EXPECT_EQ(after.at(component), before.at(component)) << component;
    }
    EXPECT_EQ(SessionWorldHash(reloaded), before_hash)
        << "before: " << before.dump() << "\nafter: " << after.dump();
    jobs.shutdown();
}

INSTANTIATE_TEST_SUITE_P(LegacyFields,
                         LegacyFieldRoundtripTest,
                         ::testing::Values(LegacyFieldCase{true, false},
                                           LegacyFieldCase{false, false},
                                           LegacyFieldCase{true, true},
                                           LegacyFieldCase{false, true}));

} // namespace
