// Coming near a generated structure is recognised, recorded once and kept by the save.

#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/DiscoveredPlacesPersistence.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/PlaceDiscovery.h"
#include "luminumbra_common/world/StructurePlacement.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace P = Luminumbra::Persistence;
using Luminumbra::IVec3;
using Luminumbra::JobSystem;
using Luminumbra::Vec3;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::world::DiscoveredPlace;
using Luminumbra::world::DiscoveredPlaces;
using Luminumbra::world::GameSession;
using Luminumbra::world::PlaceSearchGate;
using Luminumbra::world::PlacesReached;

TEST(DiscoveredPlacesTest, KeepsTheFirstVisitInOrderAndRefusesInvalidPlaces) {
    DiscoveredPlaces places;
    EXPECT_TRUE(places.add({"ruin", {5, 1, 6}, 10}));
    EXPECT_TRUE(places.add({"cairn", {5, 1, 6}, 11}));
    EXPECT_TRUE(places.add({"cairn", {-50, 2, 6}, 12}));
    // The ground may have been dug since; the place is still the same one.
    EXPECT_FALSE(places.add({"ruin", {5, 0, 6}, 99}));
    EXPECT_FALSE(places.add({"", {1, 1, 1}, 1}));
    EXPECT_FALSE(places.add({"Not a kind", {1, 1, 1}, 1}));
    EXPECT_FALSE(places.add({"ruin", {std::numeric_limits<std::int32_t>::max(), 1, 1}, 1}));
    ASSERT_EQ(places.places().size(), 3u);
    EXPECT_EQ(places.places()[0], (DiscoveredPlace{"ruin", {5, 1, 6}, 10}));
    EXPECT_EQ(places.places()[2].tick, 12u);
    EXPECT_TRUE(places.contains("cairn", {-50, 700, 6}));
    EXPECT_FALSE(places.contains("ruin", {-50, 2, 6}));
}

TEST(DiscoveredPlacesTest, SavedFormRoundTripsAndRefusesDamage) {
    DiscoveredPlaces places;
    EXPECT_TRUE(P::SerializeDiscoveredPlaces(places).empty());
    ASSERT_TRUE(places.add({"ruin", {-5, -1, 6}, 10}));
    ASSERT_TRUE(places.add({"cairn", {500, 31, -600}, std::uint64_t{1} << 40}));
    const auto bytes = P::SerializeDiscoveredPlaces(places);

    DiscoveredPlaces decoded;
    std::string error;
    ASSERT_TRUE(P::DecodeDiscoveredPlaces(bytes, decoded, error)) << error;
    EXPECT_EQ(decoded.places(), places.places());

    for (std::size_t size = 0; size < bytes.size(); ++size)
        EXPECT_FALSE(P::DecodeDiscoveredPlaces(bytes.substr(0, size), decoded, error)) << size;
    for (std::size_t at = 0; at < bytes.size(); ++at) {
        auto damaged = bytes;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x04);
        EXPECT_FALSE(P::DecodeDiscoveredPlaces(damaged, decoded, error)) << at;
    }
    EXPECT_FALSE(P::DecodeDiscoveredPlaces(bytes + "x", decoded, error));
    // A refused decode leaves the earlier result alone.
    EXPECT_EQ(decoded.places(), places.places());
}

TEST(DiscoveredPlacesTest, SearchRunsOncePerSquare) {
    PlaceSearchGate gate;
    EXPECT_TRUE(gate.enter({1.0f, 5.0f, 1.0f}));
    EXPECT_FALSE(gate.enter({1.5f, 5.5f, 0.5f}));
    EXPECT_TRUE(gate.enter({3.0f, 5.0f, 1.0f}));
    EXPECT_FALSE(gate.enter({std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f}));
    EXPECT_FALSE(gate.enter({0.0f, std::numeric_limits<float>::infinity(), 0.0f}));
    gate.clear();
    EXPECT_TRUE(gate.enter({3.0f, 5.0f, 1.0f}));
}

class DiscoveredPlacesSessionTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        m_jobs.startup(1);
    }
    void Configure(GameSession& session) {
        session.SetRootPath(m_root.root_string());
        session.SetJobSystem(&m_jobs);
        session.SetActiveRegionsEnabled(GetParam());
        session.SetAetherStateEnabled(false);
        session.SetWeatherRainEnabled(false);
        if (GetParam())
            session.SetRegionSchedulerConfig(
                {.work_limit = 0, .hold_ticks = 8, .reduced_shift = 4});
    }
    // A structure of the shipped data that this world really stamps.
    static std::optional<DiscoveredPlace> StandingPlace(GameSession& session) {
        const auto& world = *session.GetWorldSystem();
        for (const auto& pool : world.structure_pools()) {
            for (auto site :
                 Luminumbra::World::SitesInArea(pool, world.get_seed(), -1500, -1500, 1500, 1500)) {
                const float ground = world.GetTerrainHeightAt(static_cast<float>(site.origin.x),
                                                              static_cast<float>(site.origin.z));
                site.origin.y = static_cast<int>(std::floor(ground));
                if (ground > 1.0f && !world.AssembleSite(pool, site).empty())
                    return DiscoveredPlace{pool.type, site.origin, 0};
            }
        }
        return std::nullopt;
    }
    static Vec3 Beside(const DiscoveredPlace& place, float away) {
        return {static_cast<float>(place.position.x) + 0.5f + away,
                static_cast<float>(place.position.y) + 1.0f,
                static_cast<float>(place.position.z) + 0.5f};
    }
    static std::string Hash(GameSession& session) {
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        return result.capture ? result.capture->composite : std::string{};
    }

    HeadlessRoot m_root;
    JobSystem m_jobs;
};

TEST_P(DiscoveredPlacesSessionTest, ComingNearIsRecordedOnceSavedAndNotHashed) {
    ASSERT_TRUE(P::member_path_allowed(P::kDiscoveredPlacesPath));
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Places", "4242", "default"));
    const auto place = StandingPlace(session);
    if (!place)
        FAIL() << "no place to stand at";
    const auto hash = Hash(session);

    // Too far above, then beside it, then again.
    session.SetLocalPlayerSimulationPosition(Beside(*place, 0.0f) + Vec3(0, 200, 0), false);
    EXPECT_FALSE(session.GetDiscoveredPlaces().contains(place->kind, place->position));
    session.SetLocalPlayerSimulationPosition(Beside(*place, 4.0f), false);
    ASSERT_TRUE(session.GetDiscoveredPlaces().contains(place->kind, place->position));
    session.SetLocalPlayerSimulationPosition(Beside(*place, 0.0f), false);
    const auto found = session.GetDiscoveredPlaces().places();
    EXPECT_EQ(std::ranges::count_if(found,
                                    [&](const DiscoveredPlace& other) {
                                        return other.kind == place->kind &&
                                               other.position == place->position;
                                    }),
              1);
    // With regions on, the player's position itself is part of the hash.
    if (!GetParam()) {
        EXPECT_EQ(Hash(session), hash);
    }

    const auto save = m_root.path() / "places";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    EXPECT_TRUE(P::WorldSaveService::validate_save(save));
    ASSERT_TRUE(fs::exists(save / P::kDiscoveredPlacesPath));

    GameSession loaded;
    Configure(loaded);
    ASSERT_TRUE(loaded.CreateTransientWorld("Places", "4242", "default"));
    ASSERT_TRUE(loaded.LoadWorldStateFrom(save)) << loaded.GetWorldOpenError();
    EXPECT_EQ(loaded.GetDiscoveredPlaces().places(), found);
}

TEST_P(DiscoveredPlacesSessionTest, EveryPlayerOfAHostedWorldAddsToOneList) {
    GameSession host;
    GameSession visitor;
    Configure(host);
    Configure(visitor);
    ASSERT_TRUE(host.CreateWorld("Host", "4242", "default"));
    ASSERT_TRUE(visitor.CreateWorld("Visitor", "4242", "default"));
    const auto place = StandingPlace(host);
    if (!place)
        FAIL() << "no place to stand at";
    const std::vector<Vec3> players{Beside(*place, 2000.0f), Beside(*place, 3.0f)};
    host.SetReplicatedSimulationAnchors(players);
    visitor.SetReplicatedSimulationAnchors(players);
    EXPECT_TRUE(host.GetDiscoveredPlaces().contains(place->kind, place->position));
    EXPECT_EQ(host.GetDiscoveredPlaces().places(), visitor.GetDiscoveredPlaces().places());
}

TEST_P(DiscoveredPlacesSessionTest, DamagedListRefusesTheLoad) {
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Damaged", "4242", "default"));
    const auto place = StandingPlace(session);
    if (!place)
        FAIL() << "no place to stand at";
    session.SetLocalPlayerSimulationPosition(Beside(*place, 0.0f), false);
    const auto save = m_root.path() / "damaged";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    auto bytes = ReadClockTestFile(save / P::kDiscoveredPlacesPath);
    ASSERT_FALSE(bytes.empty());
    bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 0x10);
    std::ofstream(save / P::kDiscoveredPlacesPath, std::ios::binary | std::ios::trunc) << bytes;
    EXPECT_FALSE(P::WorldSaveService::validate_save(save));
    EXPECT_FALSE(session.LoadWorldStateFrom(save));
}

INSTANTIATE_TEST_SUITE_P(Regions, DiscoveredPlacesSessionTest, ::testing::Bool());

} // namespace
