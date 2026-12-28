// What the use key offers and does at a plant or a wild tree.
#include "../support/GameSessionTestWorld.h"

#include "luminumbra_client/app/PlantUse.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/WildTrees.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/PlantSites.h"
#include "luminumbra_common/world/RockSites.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::Client::App;
namespace Farm = luminumbra::foliage;
constexpr double kFrame = 1.0 / 60.0;

class PlantUseTest : public testing::Test {
protected:
    PlantUse use;
    double now = 10.0;

    std::optional<PlantVerb> Hold(PlantOffer offer, double seconds) {
        for (const double end = now + seconds; now < end; now += kFrame)
            if (const auto verb = use.Update(offer, true, now))
                return verb;
        return std::nullopt;
    }
    std::optional<PlantVerb> LetGo(PlantOffer offer) {
        now += kFrame;
        return use.Update(offer, false, now);
    }
};

TEST_F(PlantUseTest, ATapWatersAndHarvestsWhatIsRipe) {
    EXPECT_EQ(Hold({}, 0.1), std::nullopt);
    EXPECT_EQ(LetGo({}), PlantVerb::Water);
    EXPECT_EQ(LetGo({}), std::nullopt) << "once";
    EXPECT_EQ(Hold({.ripe = true}, 0.1), std::nullopt);
    EXPECT_EQ(LetGo({.ripe = true}), PlantVerb::Harvest);
}

TEST_F(PlantUseTest, HoldingFeedsOnceAndAnEarlyReleaseDoesNothing) {
    EXPECT_EQ(Hold({.ripe = true}, 1.5), PlantVerb::Feed);
    EXPECT_EQ(Hold({.ripe = true}, 3.0), std::nullopt);
    EXPECT_EQ(LetGo({.ripe = true}), std::nullopt);
    EXPECT_EQ(Hold({}, 0.6), std::nullopt);
    EXPECT_GT(use.Progress(), 0.4f);
    EXPECT_EQ(LetGo({}), std::nullopt);
}

TEST_F(PlantUseTest, AKeyThatWasAlreadyDownDoesNothing) {
    use.Leave(true);
    EXPECT_EQ(Hold({}, 2.0), std::nullopt);
    EXPECT_EQ(LetGo({}), std::nullopt);
}

TEST_F(PlantUseTest, ThePromptNamesTheKeyAndTheAction) {
    const auto ripe = PlantPrompt({.ripe = true}, "F", 0.0f);
    EXPECT_NE(ripe.find("<strong>F</strong> Harvest"), std::string::npos);
    EXPECT_NE(PlantPrompt({}, "F", 0.0f).find("Water"), std::string::npos);
    EXPECT_NE(PlantPrompt({}, "F", 0.5f).find("50%"), std::string::npos);
    EXPECT_NE(PlantPrompt({}, "<", 0.0f).find("&lt;"), std::string::npos);
}

TEST_F(PlantUseTest, AWildTreeIsOfferedAndUsedInARealWorld) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateTransientWorld("Wild trees", "1337", "default"));
    const auto& world = *session.GetWorldSystem();
    auto& registry = session.GetRegistry();
    std::optional<Luminumbra::Vec3> tree;
    for (int i = 0; i < 3600 && !tree; ++i) {
        const float x = 100.0f + 4.0f * static_cast<float>(i % 60);
        const float z = 100.0f + 4.0f * static_cast<float>(i / 60);
        const Luminumbra::Vec3 at(x, world.GetTerrainHeightAt(x, z), z);
        const auto offer = use.OfferAt(registry, world, at);
        if (!offer.has_value())
            continue;
        EXPECT_TRUE(offer->ripe);
        tree = at;
    }
    ASSERT_TRUE(tree.has_value());
    const auto at = tree.value_or(Luminumbra::Vec3(0.0f));
    const auto plant = Farm::TendedPlantAt(registry, world, at, 0);
    ASSERT_TRUE(registry.valid(plant));
    EXPECT_EQ(Farm::TendedPlantAt(registry, world, at, 1), plant) << "one tree is one plant";
    using Luminumbra::Components::PlantDiseaseState;
    auto& health = registry.get_or_emplace<Luminumbra::Components::PlantHealthComponent>(plant);
    const auto was = health.state;
    health.state = static_cast<std::uint8_t>(PlantDiseaseState::Dead);
    const auto dead = use.OfferAt(registry, world, at);
    EXPECT_EQ(dead, std::nullopt) << "a dead plant has no use for anything";
    registry.get<Luminumbra::Components::PlantHealthComponent>(plant).state = was;
    Farm::FarmingController farm;
    ASSERT_TRUE(farm.Harvest(registry, plant).harvestable);
    ASSERT_TRUE(registry.valid(plant));
    const auto after = use.OfferAt(registry, world, at);
    if (!after) {
        FAIL() << "after is missing";
    }
    EXPECT_FALSE(after->ripe) << "now it needs care again";
    EXPECT_TRUE(after->water && after->feed);

    // The order of the use key follows what the plant can use at this moment.
    const std::string food = "berries";
    EXPECT_EQ(ChoosePlantOrFood(false, after, food).food, std::nullopt) << "the plant comes first";
    for (int i = 0; i < 2; ++i)
        ASSERT_TRUE(farm.Fertilize(registry, plant));
    const auto tended = use.OfferAt(registry, world, at);
    EXPECT_EQ(tended, std::nullopt) << "it has all it can use";
    EXPECT_EQ(ChoosePlantOrFood(false, tended, food).food, food);
    registry.ctx().emplace<Farm::FarmingReplayGate>().blocked = true;
    registry.patch<Luminumbra::Components::PlantGrowthComponent>(
        plant, [](auto& growth) { growth.tended = 0; });
    EXPECT_EQ(use.OfferAt(registry, world, at), std::nullopt) << "farming is held back";
}

TEST_F(PlantUseTest, ThePlantComesBeforeTheFoodInTheHand) {
    const PlantOffer thirsty;
    EXPECT_EQ(ChoosePlantOrFood(false, thirsty, "berries"), (PlantOrFood{thirsty, std::nullopt}));
    EXPECT_EQ(ChoosePlantOrFood(false, std::nullopt, "berries"),
              (PlantOrFood{std::nullopt, "berries"}));
    EXPECT_EQ(ChoosePlantOrFood(true, thirsty, "berries"), PlantOrFood{}) << "a chest is nearer";
}

TEST_F(PlantUseTest, ThePromptNamesOnlyWhatTheKeyWillDo) {
    const PlantOffer hungry{.ripe = false, .water = false, .feed = true};
    EXPECT_EQ(PlantPrompt(hungry, "F", 0.0f), "<div>Hold <strong>F</strong> Feed</div>");
    EXPECT_EQ(Hold(hungry, 0.1), std::nullopt);
    EXPECT_EQ(LetGo(hungry), std::nullopt);
    const PlantOffer ripe{.ripe = true, .water = false, .feed = false};
    EXPECT_EQ(PlantPrompt(ripe, "F", 0.0f), "<div><strong>F</strong> Harvest</div>");
    EXPECT_EQ(Hold(ripe, 2.0), std::nullopt) << "there is nothing to feed";
    EXPECT_EQ(LetGo(ripe), PlantVerb::Harvest);
}

// A session saves where the player stood as the spawn point. The trees must not follow.
TEST_F(PlantUseTest, AMovedSpawnPointNeitherMovesNorHidesTrees) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateTransientWorld("Moved spawn", "1337", "default"));
    const auto& world = *session.GetWorldSystem();
    const auto trees = [&] {
        std::vector<Luminumbra::Vec3> out;
        for (int cz = 0; cz < 3; ++cz)
            for (int cx = 0; cx < 3; ++cx)
                for (const auto& tree :
                     Luminumbra::World::StandingTrees(static_cast<std::uint64_t>(world.get_seed()),
                                                      Luminumbra::World::ScatterBiomeNames(world),
                                                      Luminumbra::World::WorldPlantRules(world),
                                                      Luminumbra::World::ScatterWorldQueries(world),
                                                      cx,
                                                      cz))
                    out.push_back(tree.position);
        return out;
    };
    const auto before = trees();
    ASSERT_FALSE(before.empty());
    session.SetSpawnPoint(before.front());
    EXPECT_EQ(trees(), before);
    EXPECT_TRUE(use.OfferAt(session.GetRegistry(), world, before.front()).has_value());
}

} // namespace
