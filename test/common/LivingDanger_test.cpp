// Fire and sickness among the live plants: the saved rule, lightning, spread, wind, wet
// ground, the caps, regrowth, saves, checkpoints and two agreeing sessions.
#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/DiseaseComponents.h"
#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/FireSpreadSystem.h"
#include "luminumbra_common/systems/PlantDiseaseSystem.h"
#include "luminumbra_common/systems/PlantGrowthSystem.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/LivingDanger.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace Luminumbra::Components;
using Luminumbra::ComponentRecord;
using Luminumbra::world::GameSession;
using Luminumbra::world::LivingDanger;
using Luminumbra::world::PlantCondition;
using Luminumbra::world::PlantConditionOf;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
namespace P = Luminumbra::Persistence;
namespace fol = luminumbra::foliage;

entt::entity
Plant(entt::registry& registry, std::uint64_t id, const glm::vec3& at, PlantStage stage) {
    const auto plant = Luminumbra::TestSupport::ClockTestPlant(registry, {at.x, at.y, at.z}, id);
    registry.get<PlantGrowthComponent>(plant).stage = static_cast<std::uint8_t>(stage);
    return plant;
}

// Plants of a bare registry, stepped in the order of a session's tick.
struct Field {
    entt::registry registry;
    LivingDanger danger;
    std::uint64_t tick = 0;
    std::uint32_t wetness = 0;
    glm::vec2 wind{0.0f};
    std::uint64_t next_id = 1;

    entt::entity Add(float x, float z, PlantStage stage = PlantStage::Fruiting) {
        return Plant(registry, next_id++, {x, 0.0f, z}, stage);
    }
    void Square(int side, float spacing) {
        for (int x = 0; x < side; ++x)
            for (int z = 0; z < side; ++z)
                Add(static_cast<float>(x) * spacing, static_cast<float>(z) * spacing);
    }
    void Step(int ticks = 1, std::span<const glm::vec3> strikes = {}) {
        const LivingDanger::Wetness wet = [&](const glm::vec3&) {
            return wetness;
        };
        for (int i = 0; i < ticks; ++i) {
            ++tick;
            std::vector<luminumbra::sim::FireIgnitionSource> sources;
            if (i == 0) {
                danger.PrepareStrikes(registry, strikes, wet);
                for (const auto& strike : strikes)
                    sources.push_back({{strike.x, strike.z}, 5.0f, 1.0f});
            }
            luminumbra::sim::RunFireSpreadOnTick<true>(registry, tick, wind, sources);
            danger.Complete(registry, 77, tick, wet);
        }
    }
    void Strike(const glm::vec3& at) {
        Step(1, std::span(&at, 1));
    }
    std::size_t Count(PlantCondition condition) const {
        std::size_t count = 0;
        for (const auto plant : registry.view<const PlantTag>())
            count += PlantConditionOf(registry, plant) == condition;
        return count;
    }
    std::size_t Fuelled() const {
        std::size_t count = 0;
        for (const auto [plant, fuel] : registry.view<const CombustibleComponent>().each())
            count += fuel.state() != BurnState::Burnt;
        return count;
    }
};

TEST(LivingDangerTest, NothingBurnsUntilTheWorldAllowsIt) {
    Field field;
    field.Square(4, 1.2f);
    EXPECT_FALSE(field.danger.WildfireAllowed()) << "Fire is off in a new world";
    field.Strike({1.0f, 0.0f, 1.0f});
    field.Step(60);
    EXPECT_TRUE(field.registry.view<CombustibleComponent>().empty());
    EXPECT_EQ(field.Count(PlantCondition::Living), 16u);

    field.danger.AllowWildfire(true);
    field.Strike({1.0f, 0.0f, 1.0f});
    EXPECT_GT(field.Count(PlantCondition::Burning), 0u);
    EXPECT_EQ(field.danger.Fires().size(), field.Count(PlantCondition::Burning));
}

TEST(LivingDangerTest, FireRunsWithTheWindThroughTheField) {
    Field field;
    field.danger.AllowWildfire(true);
    field.wind = {5.0f, 0.0f};
    std::map<int, entt::entity> row;
    for (int i = -20; i <= 20; ++i)
        row[i] = field.Add(static_cast<float>(i) * 1.5f, 0.0f);
    field.Strike({0.0f, 0.0f, 0.0f});
    ASSERT_GT(field.Count(PlantCondition::Burning), 0u);
    field.Step(1'800);
    EXPECT_EQ(PlantConditionOf(field.registry, row[20]), PlantCondition::Burnt)
        << "The fire must reach 30 m downwind, far beyond the strike";
    EXPECT_EQ(PlantConditionOf(field.registry, row[-20]), PlantCondition::Living);
    EXPECT_TRUE(field.danger.Fires().empty()) << "A fire ends when its fuel does";
    EXPECT_EQ(field.Fuelled(), 0u) << "Living plants keep no fuel after the fire";
}

TEST(LivingDangerTest, WetGroundStopsAFireAndPutsItOut) {
    Field wet;
    wet.Square(4, 1.2f);
    wet.danger.AllowWildfire(true);
    wet.wetness = LivingDanger::kSoakedMilli;
    wet.Strike({1.0f, 0.0f, 1.0f});
    wet.Step(30);
    EXPECT_EQ(wet.Count(PlantCondition::Living), 16u);

    Field rained;
    rained.Square(4, 1.2f);
    rained.danger.AllowWildfire(true);
    rained.Strike({1.0f, 0.0f, 1.0f});
    ASSERT_GT(rained.Count(PlantCondition::Burning), 0u);
    rained.wetness = 1'000;
    rained.Step(2 * LivingDanger::kScanTicks);
    EXPECT_EQ(rained.Count(PlantCondition::Burning), 0u);
    EXPECT_EQ(rained.Count(PlantCondition::Burnt), 0u) << "Rain saves a plant that still burns";
}

TEST(LivingDangerTest, TheBurningAreaIsBounded) {
    Field field;
    field.Square(40, 1.0f);
    field.danger.AllowWildfire(true);
    field.Strike({20.0f, 0.0f, 20.0f});
    for (int i = 0; i < 1'500; ++i) {
        field.Step();
        ASSERT_LE(field.Fuelled(), LivingDanger::kMaxFuelled);
        ASSERT_LE(field.registry.view<CombustibleComponent>().size(), LivingDanger::kMaxScorched);
    }
    EXPECT_GT(field.Count(PlantCondition::Burnt), 50u) << "The caps must be what stops this fire";
    EXPECT_GE(field.Count(PlantCondition::Living), 1'600u - LivingDanger::kMaxScorched);
}

TEST(LivingDangerTest, SwitchingTheRuleOffPutsEveryFireOut) {
    Field field;
    field.Square(4, 1.2f);
    field.danger.AllowWildfire(true);
    field.Strike({1.0f, 0.0f, 1.0f});
    ASSERT_GT(field.Count(PlantCondition::Burning), 0u);
    field.danger.AllowWildfire(false);
    field.Step();
    EXPECT_EQ(field.Count(PlantCondition::Living), 16u);
    EXPECT_TRUE(field.danger.Fires().empty());
}

TEST(LivingDangerTest, ABurntPlantStandsForADayAndThenResprouts) {
    Field field;
    const auto plant = field.Add(0.0f, 0.0f);
    field.danger.AllowWildfire(true);
    field.Strike({0.0f, 0.0f, 0.0f});
    ASSERT_EQ(PlantConditionOf(field.registry, plant), PlantCondition::Burning);
    field.Step(700);
    ASSERT_EQ(PlantConditionOf(field.registry, plant), PlantCondition::Burnt);
    EXPECT_TRUE(fol::PlantStandsDead(field.registry, plant));
    const auto before = field.registry.get<PlantGrowthComponent>(plant).stage;
    // The rule only stops fires: what burnt still grows back.
    field.danger.AllowWildfire(false);
    field.Step(static_cast<int>(LivingDanger::kRegrowTicks) - 700);
    EXPECT_EQ(field.registry.get<PlantGrowthComponent>(plant).stage, before);
    field.Step(701);
    EXPECT_EQ(PlantConditionOf(field.registry, plant), PlantCondition::Living);
    EXPECT_EQ(field.registry.get<PlantGrowthComponent>(plant).stage,
              static_cast<std::uint8_t>(PlantStage::Seed));
}

TEST(LivingDangerTest, AFireWarmsABodyBesideIt) {
    using Luminumbra::world::BodyNeedsModule;
    Field field;
    field.Add(0.0f, 0.0f);
    field.danger.AllowWildfire(true);
    field.Strike({0.0f, 0.0f, 0.0f});
    ASSERT_EQ(field.danger.Fires().size(), 1u);
    const Luminumbra::world::Hearths none;
    BodyNeedsModule felt(none, field.danger), unfelt(none);
    const BodyNeedsModule::Probe rain{.rain_milli = [](const glm::vec3&) { return 1'000u; },
                                      .sky_open_milli = [](const glm::vec3&) { return 1'000u; },
                                      .blocked =
                                          [](const glm::vec3&, const glm::vec3&) {
                                              return false;
                                          }};
    const std::vector<BodyNeedsModule::Person> people{
        {.key = {luminumbra::body::BodyKind::Avatar, 1, 1}, .feet = {1.0f, 0.0f, 0.0f}}};
    for (std::uint64_t tick = 1; tick <= 600; ++tick) {
        felt.Advance(tick, people, rain);
        unfelt.Advance(tick, people, rain);
    }
    ASSERT_EQ(felt.All().size(), 1u);
    ASSERT_EQ(unfelt.All().size(), 1u);
    EXPECT_NE(felt.All()[0].needs, unfelt.All()[0].needs) << "The fire must reach the body";
}

// --- Sickness ---

void Infect(Field& field, entt::entity plant, std::uint16_t resistance) {
    field.registry.emplace<PlantHealthComponent>(
        plant,
        PlantHealthComponent{.infection = fol::kInfectThreshold,
                             .resistance = resistance,
                             .state = static_cast<std::uint8_t>(PlantDiseaseState::Infected)});
}

void Sicken(Field& field, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        fol::RunPlantDiseaseOnTick(field.registry, field.tick + 1, 77);
        field.Step();
    }
}

TEST(LivingDangerTest, OutbreaksStartOnlyInCrowdedPlants) {
    const auto ticks_to_outbreak = [](float spacing) -> std::uint64_t {
        Field field;
        field.Square(5, spacing);
        const LivingDanger::Wetness wet = [](const glm::vec3&) {
            return 1'000u;
        };
        for (std::uint64_t round = 1; round <= 3'000; ++round) {
            const auto tick = round * LivingDanger::kOutbreakTicks;
            field.danger.Complete(field.registry, 77, tick, wet);
            if (field.Count(PlantCondition::Sick) != 0)
                return tick;
        }
        return 0;
    };
    const auto crowded = ticks_to_outbreak(1.0f);
    EXPECT_NE(crowded, 0u) << "Nothing falls sick in fifty hours of wet, crowded ground";
    EXPECT_EQ(ticks_to_outbreak(1.0f), crowded) << "The same world must fall sick alike";
    EXPECT_EQ(ticks_to_outbreak(10.0f), 0u);
}

TEST(LivingDangerTest, SicknessReachesTheNeighbours) {
    Field field;
    const auto first = field.Add(0.0f, 0.0f);
    const auto beside = field.Add(1.0f, 0.0f);
    const auto apart = field.Add(20.0f, 0.0f);
    Infect(field, first, 0);
    Sicken(field, LivingDanger::kScanTicks);
    EXPECT_TRUE(field.registry.all_of<PlantHealthComponent>(beside));
    EXPECT_FALSE(field.registry.all_of<PlantHealthComponent>(apart));
}

TEST(LivingDangerTest, AWitheredPlantStandsAndThenResprouts) {
    Field field;
    const auto plant = field.Add(0.0f, 0.0f);
    field.danger.AllowWildfire(true);
    Infect(field, plant, 0);
    Sicken(field, 3 * static_cast<int>(fol::kSickTicks));
    ASSERT_EQ(PlantConditionOf(field.registry, plant), PlantCondition::Withered);
    EXPECT_TRUE(fol::PlantStandsDead(field.registry, plant));
    Sicken(field, static_cast<int>(LivingDanger::kRegrowTicks) + 100);
    EXPECT_EQ(PlantConditionOf(field.registry, plant), PlantCondition::Living);
}

// --- In a running world ---

class LivingDangerSessionTest : public ::testing::Test {
protected:
    static constexpr std::uint64_t kStrikeTick = 5;

    void SetUp() override {
        m_jobs.startup(1);
    }
    // One strike lands within 32 m of the anchor at kStrikeTick.
    std::unique_ptr<GameSession>
    Session(LivingDanger* danger, bool persistent = false, bool rain = false) {
        using Luminumbra::Systems::WeatherCategory;
        auto session = std::make_unique<GameSession>(
            Luminumbra::world::OwnerContinuationOptions{.owner_continuation = !persistent});
        session->SetRootPath(m_root.root_string());
        session->SetJobSystem(&m_jobs);
        session->SetActiveRegionsEnabled(true);
        session->SetAetherStateEnabled(!persistent);
        session->SetWeatherRainEnabled(false);
        if (std::string error; danger && !danger->Register(*session, error))
            throw std::runtime_error(error);
        const auto category = rain ? WeatherCategory::Rain : WeatherCategory::Clear;
        const std::uint16_t fall = rain ? 65535 : 0;
        Luminumbra::Systems::WeatherSchedule schedule;
        schedule.phases = {{.start_tick = 0, .category = category, .precipitation = fall},
                           {.start_tick = 10, .category = category, .precipitation = fall}};
        schedule.strike_tick = kStrikeTick;
        if (!session->SetWeatherSchedule(schedule))
            throw std::runtime_error("The weather was refused");
        if (!(persistent ? session->CreateWorld("Danger", "4242", "default")
                         : session->CreateTransientWorld("Danger", "4242", "default")))
            throw std::runtime_error(session->GetWorldOpenError());
        return session;
    }
    // Rows over the whole square around the spawn that a scheduled strike can hit.
    static void Sow(GameSession& session, float spacing = 3.0f) {
        const glm::vec3 centre = session.GetMetadata().spawnPoint;
        const auto rows = static_cast<int>(36.0f / spacing);
        for (int x = -rows; x <= rows; ++x)
            for (int z = -rows; z <= rows; ++z)
                Plant(session.GetRegistry(),
                      0,
                      {centre.x + static_cast<float>(x) * spacing,
                       0.0f,
                       centre.z + static_cast<float>(z) * spacing},
                      PlantStage::Fruiting);
    }
    static void Allow(GameSession& session) {
        using namespace Luminumbra::Commands;
        const auto result = session.SubmitCommand(
            "danger.wildfire 1",
            {EntryPoint::Shortcut, Authority::Authoritative, Permission::Modify});
        ASSERT_EQ(result.status, Status::Queued) << result.message;
    }
    static void Tick(GameSession& session, int ticks = 1) {
        for (int i = 0; i < ticks; ++i) {
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            ASSERT_FALSE(session.GetRegionSchedulerFault());
        }
    }
    static std::string Hash(GameSession& session) {
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        return result.capture ? result.capture->composite : std::string{};
    }
    static std::size_t Count(GameSession& session, PlantCondition condition) {
        const auto& registry = session.GetRegistry();
        std::size_t count = 0;
        for (const auto plant : registry.view<const PlantTag>())
            count += PlantConditionOf(registry, plant) == condition;
        return count;
    }

    Luminumbra::TestSupport::HeadlessRoot m_root;
    Luminumbra::JobSystem m_jobs;
};

TEST_F(LivingDangerSessionTest, LightningLightsPlantsOnlyWhereTheRuleAllowsIt) {
    LivingDanger gentle, wild, wet;
    auto off = Session(&gentle);
    auto on = Session(&wild);
    auto rainy = Session(&wet, false, true);
    for (auto* session : {off.get(), on.get(), rainy.get()})
        Sow(*session);
    ASSERT_NO_FATAL_FAILURE(Allow(*on));
    ASSERT_NO_FATAL_FAILURE(Allow(*rainy));
    for (auto* session : {off.get(), on.get(), rainy.get()})
        ASSERT_NO_FATAL_FAILURE(Tick(*session, static_cast<int>(kStrikeTick) + 1));
    EXPECT_EQ(Count(*off, PlantCondition::Burning), 0u);
    EXPECT_GT(Count(*on, PlantCondition::Burning), 0u);
    EXPECT_EQ(Count(*rainy, PlantCondition::Burning), 0u) << "Rain must keep the plants from it";
    ASSERT_NO_FATAL_FAILURE(Tick(*on, 700));
    EXPECT_GT(Count(*on, PlantCondition::Burnt), 0u);
}

TEST_F(LivingDangerSessionTest, TwoSessionsBurnAlike) {
    LivingDanger first, second;
    auto host = Session(&first);
    auto peer = Session(&second);
    for (auto* session : {host.get(), peer.get()}) {
        Sow(*session);
        ASSERT_NO_FATAL_FAILURE(Allow(*session));
    }
    for (int i = 0; i < 10; ++i) {
        ASSERT_NO_FATAL_FAILURE(Tick(*host, 30));
        ASSERT_NO_FATAL_FAILURE(Tick(*peer, 30));
        ASSERT_EQ(Hash(*host), Hash(*peer)) << i;
    }
    EXPECT_GT(Count(*host, PlantCondition::Burning) + Count(*host, PlantCondition::Burnt), 0u);
}

TEST_F(LivingDangerSessionTest, ASaveKeepsTheRuleAndTheBurntPlants) {
    LivingDanger danger;
    auto session = Session(&danger, true);
    Sow(*session);
    ASSERT_NO_FATAL_FAILURE(Allow(*session));
    ASSERT_NO_FATAL_FAILURE(Tick(*session, 700));
    const auto burnt = Count(*session, PlantCondition::Burnt);
    const auto burning = Count(*session, PlantCondition::Burning);
    ASSERT_GT(burnt, 0u);
    const auto hash = Hash(*session);
    const auto save = m_root.path() / "burnt";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    danger.AllowWildfire(false);
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_TRUE(danger.WildfireAllowed());
    EXPECT_EQ(Count(*session, PlantCondition::Burnt), burnt);
    EXPECT_EQ(Count(*session, PlantCondition::Burning), burning);
    EXPECT_EQ(Hash(*session), hash);
}

TEST_F(LivingDangerSessionTest, AGuestThatJoinsDuringAFireAgreesWithTheHost) {
    LivingDanger danger, received;
    auto host = Session(&danger);
    Sow(*host);
    ASSERT_NO_FATAL_FAILURE(Allow(*host));
    ASSERT_NO_FATAL_FAILURE(Tick(*host, 30));
    ASSERT_GT(Count(*host, PlantCondition::Burning), 0u);
    RuntimeCheckpointReport report;
    std::string bytes;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const auto world = RuntimeCheckpoint::Restore(bytes, Session(&received), m_root.path(), report);
    ASSERT_TRUE(world) << report.error;
    EXPECT_TRUE(received.WildfireAllowed());
    for (int i = 0; i < 20; ++i) {
        ASSERT_NO_FATAL_FAILURE(Tick(*host, 15));
        ASSERT_NO_FATAL_FAILURE(Tick(world->session(), 15));
        ASSERT_EQ(Hash(world->session()), Hash(*host)) << i;
    }
}

TEST_F(LivingDangerSessionTest, AWorldWithTheRuleOffKeepsItsHash) {
    LivingDanger danger;
    auto plain = Session(nullptr);
    auto with = Session(&danger);
    const auto hash = Hash(*plain);
    ASSERT_FALSE(hash.empty());
    EXPECT_EQ(Hash(*with), hash);
    ASSERT_NO_FATAL_FAILURE(Allow(*with));
    ASSERT_NO_FATAL_FAILURE(Tick(*with));
    ASSERT_NO_FATAL_FAILURE(Tick(*plain));
    EXPECT_NE(Hash(*with), Hash(*plain)) << "The rule itself is authority";
}

TEST(LivingDangerTest, ABadRecordIsRefused) {
    LivingDanger danger;
    const auto module = danger.Module();
    const auto& codec = module.components.at(0);
    std::string reason;
    for (const auto& bad :
         {ComponentRecord{2, "\1"}, ComponentRecord{1, "\2"}, ComponentRecord{1, ""}})
        EXPECT_FALSE(codec.validate(std::span(&bad, 1), reason));
    const ComponentRecord good{1, "\1"};
    EXPECT_TRUE(codec.validate(std::span(&good, 1), reason));
}

} // namespace
