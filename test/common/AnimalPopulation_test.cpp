// The rules that decide how many animals live, stepped on their own over many simulated hours.
// The terrain, species, founders and numbers are the shipped ones. Nothing else of a world runs.

#include "ai/CreatureCoarse.h"
#include "ai/CreaturePersistence.h"
#include "ai/DecompositionSystem.h"
#include "ai/EcologyTuningConfig.h"
#include "ai/HerdAlarmSystem.h"
#include "ai/LifespanSystem.h"
#include "ai/SimTuningConfig.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/RegionPopulator.h"
#include "world/TerrainPresetLoader.h"
#include "world/WildlifeGround.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

namespace {
using namespace Luminumbra;
namespace A = luminumbra::ai;
namespace C = Components;
namespace W = Luminumbra::world;
using Json = nlohmann::json;

constexpr std::uint32_t kHour = 108000; // ticks
constexpr int kHours = 16;

struct Census {
    std::size_t prey = 0, predators = 0, young = 0, adult = 0, old = 0, species = 0;
    [[nodiscard]] std::size_t All() const {
        return prey + predators;
    }
};
using Curve = std::vector<Census>;

void Print(const char* name, const std::string& where, std::uint32_t seed, const Curve& curve) {
    std::printf("%s %s seed %u, by hour: prey+predators (young/adult/old, species)\n ",
                name,
                where.c_str(),
                seed);
    for (const auto& c : curve)
        std::printf(
            " %zu+%zu(%zu/%zu/%zu,%zu)", c.prey, c.predators, c.young, c.adult, c.old, c.species);
    std::printf("\n");
}

A::ReproductionTuning ShippedLives() {
    return A::ResolveReproductionTuning(luminumbra::core::SystemConfig::LoadFromFile(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/game/systems.json"));
}

A::EcologyTuning ShippedEcology() {
    return A::ResolveEcologyTuning(luminumbra::core::SystemConfig::LoadFromFile(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/game/systems.json"));
}

// One player stands still in a generated world; the regions around it are open.
class Wildlife {
public:
    // Distant animals take steps `stretch` times as long, for a run in compressed time.
    Wildlife(const std::string& preset, std::uint32_t seed, unsigned stretch)
        : m_seed(seed)
        , m_compressed(stretch > 1) {
        const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
        std::ifstream file(root / "worlds/atlas/presets" / (preset + ".json"));
        const auto loaded =
            A::DistantPolicy::LoadSessionPreset(Json::parse(file), root / "data", true, m_policy);
        if (!loaded.ok)
            throw std::runtime_error("preset " + preset);
        m_params = loaded.params;
        std::ifstream rules(root / "data/common/sim/distant_policy.json");
        auto document = Json::parse(rules);
        for (auto& [name, entry] : document.at("creature_species").items()) {
            auto& travel = entry.at("coarse_travel_m_per_cadence");
            travel = std::min(512u, travel.get<unsigned>() * stretch);
        }
        auto policy = std::make_shared<A::DistantPolicy>();
        std::string error;
        if (!A::DistantPolicy::Parse(
                document.dump(), *m_params.worldgen_dependencies, *policy, error))
            throw std::runtime_error(error);
        m_policy = policy;
        if (!ledger.bind_creature_content(m_policy->Identity()))
            throw std::runtime_error("content");
        ledger.collect_activations(true);
        m_terrain = std::make_unique<Systems::SHIELD_WorldSystem>(
            nullptr, nullptr, m_params, static_cast<int>(seed));
    }

    [[nodiscard]] const A::DistantPolicy& Policy() const {
        return *m_policy;
    }

    [[nodiscard]] const A::CreatureSpeciesRegistry& Species() const {
        return *m_params.worldgen_dependencies->species_table;
    }

    // Opens regions around the player and settles each one once, as a session does.
    void Schedule(const A::ReproductionTuning& lives) {
        const std::array<Vec3, 1> player{Vec3(256, 0, 256)};
        ++tick;
        const auto& plan = ledger.schedule(W::WorldClock(tick), player);
        const W::WildlifeGround ground(*m_terrain, Species(), *m_policy);
        for (const auto key : plan.activations) {
            ledger.commit_activation(key, ledger.next_persistent_id(), [] {});
            const auto founders =
                W::RegionPopulator::Plan(m_seed,
                                         key,
                                         *m_policy,
                                         ground,
                                         {.players = player,
                                          .hunts =
                                              [&](auto id) {
                                                  return Species().Find(id)->predator;
                                              }},
                                         *m_terrain,
                                         m_counts);
            for (const auto& founder : founders)
                Settle(key, founder, lives);
        }
    }

    [[nodiscard]] A::LifeStage Stage(entt::entity e, const A::ReproductionTuning& lives) const {
        const auto* kind = Species().Find(registry.get<C::CreatureComponent>(e).species_id);
        return A::LifeStageOf(
            registry, e, A::LivesOf(lives, kind, registry.try_get<C::MortalComponent>(e)));
    }

    [[nodiscard]] Census Count(const A::ReproductionTuning& lives) const {
        Census census;
        std::set<std::uint16_t> kinds;
        for (const auto e : registry.view<const C::CreatureComponent>()) {
            if (A::DecompIsDead(registry, e))
                continue;
            const auto& creature = registry.get<C::CreatureComponent>(e);
            ++(creature.is_predator ? census.predators : census.prey);
            kinds.insert(creature.species_id);
            switch (Stage(e, lives)) {
                case A::LifeStage::Young:
                    ++census.young;
                    break;
                case A::LifeStage::Adult:
                    ++census.adult;
                    break;
                case A::LifeStage::Old:
                    ++census.old;
                    break;
            }
        }
        census.species = kinds.size();
        return census;
    }

    A::BirthGround BirthGround(const A::ReproductionTuning& lives) const {
        return [this,
                natural = lives.NaturalLifetimes()](std::uint16_t id, float x, float z, float& y) {
            const std::array player{Vec3(256, 0, 256)};
            const W::WildlifeGround ground(*m_terrain, Species(), *m_policy);
            return ground.SettleBirth(id, x, z, y, player, natural);
        };
    }

    void StepDistant(const A::ReproductionTuning& lives) {
        Schedule(lives);
        const W::WildlifeGround ground(*m_terrain, Species(), *m_policy);
        A::CreatureTickAdmission admission;
        admission.Capture(registry, {}, &ledger);
        m_work.clear();
        A::StepCoarseCreatures(
            registry,
            admission,
            *m_policy,
            Species(),
            lives,
            ledger,
            m_seed,
            nullptr,
            m_work,
            [&](std::uint16_t id,
                std::int64_t from_x,
                std::int64_t from_z,
                std::int64_t to_x,
                std::int64_t to_z) {
                const auto metres = [](std::int64_t mm) {
                    return static_cast<float>(static_cast<double>(mm) / 1000);
                };
                const float fx = metres(from_x), fz = metres(from_z);
                const float tx = metres(to_x), tz = metres(to_z);
                return ground.MayWander(id, fx, fz, tx, tz) &&
                       (ground.Dry(tx, tz) || !ground.Dry(fx, fz));
            },
            BirthGround(lives));
        // A carcass lasts half a minute, which is no time at all in compressed time.
        if (m_compressed)
            for (const auto e : registry.view<C::DecayComponent>())
                registry.get<C::DecayComponent>(e).decay_duration = 1;
        A::CleanupNewbornCarcasses(registry);
    }

    // One real tick around the player: animals within reach are awake on flat open ground, the
    // others take distant steps, and they change over as they come and go.
    void StepBoth(const A::ReproductionTuning& lives, const A::EcologyTuning& ecology) {
        constexpr float dt = 1.0f / 30.0f;
        StepDistant(lives); // the regions of this tick, and the animals out of reach
        for (const auto e : registry.view<C::CreatureCoarseComponent>()) {
            auto& state = registry.get<C::CreatureCoarseComponent>(e);
            auto& at = registry.get<C::TransformComponent>(e).position;
            const bool was_near = state.tier == C::CreatureTier::Full;
            const float dx = at.x - 256.0f, dz = at.z - 256.0f;
            const float reach = was_near ? 256.0f + 64.0f : 256.0f;
            const bool near = dx * dx + dz * dz < reach * reach;
            if (near == was_near)
                continue;
            if (!near) {
                state.x_mm = static_cast<std::int64_t>(at.x * 1000.0f);
                state.z_mm = static_cast<std::int64_t>(at.z * 1000.0f);
                registry.remove<C::CreaturePhysicsComponent>(e);
            } else {
                registry.emplace_or_replace<C::CreaturePhysicsComponent>(e);
            }
            state.tier = near ? C::CreatureTier::Full : C::CreatureTier::Coarse;
        }
        A::CreatureTickAdmission admission;
        admission.Capture(registry, {}, &ledger);
        A::RunCreatureBrainSystemOnTick(registry,
                                        dt,
                                        ecology,
                                        nullptr,
                                        0.0f,
                                        0.0f,
                                        0.0f,
                                        true,
                                        &Species(),
                                        &admission,
                                        true,
                                        {},
                                        lives.NaturalLifetimes());
        A::RunMateSeekingOnTick(registry, lives, &admission, true, &Species());
        for (const auto e : registry.view<C::CreaturePhysicsComponent>()) {
            const auto& creature = registry.get<C::CreatureComponent>(e);
            if (A::DecompIsDead(registry, e))
                continue;
            const auto& owner = registry.get<C::CreatureRegionComponent>(e);
            // A wish is an adult velocity; the stage speed is applied here, as in a session.
            const float stage = A::GrowthSpeedOf(registry, e, &Species(), lives.NaturalLifetimes());
            const auto stay = [stage](float from, float wish, std::int32_t region) {
                const float low = static_cast<float>(region) * 512.0f;
                return std::clamp(from + wish * stage * dt, low + 1.0f, low + 511.0f);
            };
            auto& at = registry.get<C::TransformComponent>(e).position;
            at.x = stay(at.x, creature.wish_x, owner.owner_x);
            at.z = stay(at.z, creature.wish_z, owner.owner_z);
        }
        A::RunMatingResolveOnTick(registry,
                                  tick,
                                  m_seed,
                                  lives,
                                  &Species(),
                                  &admission,
                                  &ledger,
                                  m_policy.get(),
                                  {},
                                  BirthGround(lives));
        A::RunLifespanOnTick(registry, tick, {}, &admission);
        A::RunHerdAlarmOnTick(registry, dt, &admission);
        A::RunDecompositionOnTick(registry, tick, &admission);
        A::CleanupNewbornCarcasses(registry);
        // Animals born in a real tick take their owner and first tier the way a session gives them.
        const bool bounded = m_policy->Bounds().has_value();
        A::AttachNewbornOwnership(registry, tick, [&](entt::entity e) {
            adopted.insert(e);
            if (bounded)
                A::EnterCoarseTier(registry, e);
        });
        for (const auto e : registry.view<C::CreatureCoarseComponent>(
                 entt::exclude<C::CreaturePhysicsComponent>)) {
            if (registry.get<C::CreatureCoarseComponent>(e).tier == C::CreatureTier::Full)
                registry.emplace<C::CreaturePhysicsComponent>(e); // born this tick
        }
        for (const auto e : registry.view<C::CreaturePhysicsComponent>())
            registry.get<C::CreatureRegionComponent>(e).region_stamp = tick;
    }

    entt::registry registry;
    W::ActiveRegionLedger ledger;
    std::uint64_t tick = 0;
    std::set<entt::entity> adopted; // born in a real tick, given their owner after the births

private:
    void Settle(W::RegionKey key,
                const W::RegionPopulator::Founder& founder,
                const A::ReproductionTuning& lives) {
        std::uint64_t id = 0;
        if (!ledger.allocate_creature_id(key, m_policy->Identity(), id))
            throw std::runtime_error("no identity");
        std::optional<A::StartingLife> life;
        if (lives.NaturalLifetimes()) {
            const W::RegionRng rng(m_seed, key, W::RegionRngTag::Lifetimes, tick, id);
            life = A::DrawStartingLife(A::LivesOf(lives, Species().Find(founder.species)),
                                       rng.draw(0));
        }
        const auto e = registry.create();
        A::InstallFounderCreature(registry,
                                  e,
                                  {.persistent_id = id,
                                   .region = key,
                                   .tick = tick,
                                   .position = founder.position,
                                   .species = founder.species,
                                   .predator = founder.predator,
                                   .nocturnal = Species().Find(founder.species)->nocturnal,
                                   .female = founder.female,
                                   .life = life});
        auto& coarse = registry.get<C::CreatureCoarseComponent>(e);
        coarse.tier = C::CreatureTier::Coarse;
        coarse.x_mm = static_cast<std::int64_t>(founder.position.x * 1000.0f);
        coarse.y_mm = static_cast<std::int64_t>(founder.position.y * 1000.0f);
        coarse.z_mm = static_cast<std::int64_t>(founder.position.z * 1000.0f);
    }

    std::uint32_t m_seed;
    bool m_compressed;
    std::shared_ptr<const A::DistantPolicy> m_policy;
    Systems::TerrainGenParams m_params;
    std::unique_ptr<Systems::SHIELD_WorldSystem> m_terrain;
    A::DistantPopulation m_counts;
    std::vector<W::RegionWork> m_work;
};

// Ages, lifespans and rests shrink together, and a random walk covers the same ground.
constexpr std::uint32_t kCompression = 1024;
constexpr unsigned kStretch = 32; // the square root

Curve RunDistant(Wildlife& wildlife, A::ReproductionTuning lives) {
    for (auto* ticks : {&lives.maturity_ticks,
                        &lives.cooldown_ticks,
                        &lives.lifespan_min_ticks,
                        &lives.lifespan_max_ticks})
        *ticks /= kCompression;
    Curve curve;
    wildlife.StepDistant(lives);
    curve.push_back(wildlife.Count(lives));
    for (int hour = 1; hour <= kHours; ++hour) {
        while (wildlife.tick * kCompression < static_cast<std::uint64_t>(hour) * kHour)
            wildlife.StepDistant(lives);
        curve.push_back(wildlife.Count(lives));
    }
    return curve;
}

Curve RunBoth(Wildlife& wildlife,
              const A::ReproductionTuning& lives,
              const A::EcologyTuning& ecology,
              int hours) {
    Curve curve;
    wildlife.StepBoth(lives, ecology);
    curve.push_back(wildlife.Count(lives));
    for (int hour = 1; hour <= hours; ++hour) {
        while (wildlife.tick < static_cast<std::uint64_t>(hour) * kHour)
            wildlife.StepBoth(lives, ecology);
        curve.push_back(wildlife.Count(lives));
    }
    return curve;
}

TEST(AnimalPopulation, DistantAnimalsNeitherDieOutNorExplode) {
    const auto lives = ShippedLives();
    ASSERT_TRUE(lives.NaturalLifetimes());
    for (const std::string preset : {"default", "temperate_forest", "mountains", "flat_lands"}) {
        for (const std::uint32_t seed : {1u, 1337u, 90210u}) {
            SCOPED_TRACE(preset + " seed " + std::to_string(seed));
            {
                Wildlife before(preset, seed, kStretch);
                Print("before, distant", preset, seed, RunDistant(before, {}));
            }
            Wildlife wildlife(preset, seed, kStretch);
            const auto curve = RunDistant(wildlife, lives);
            Print("after,  distant", preset, seed, curve);
            const auto start = curve.front();
            ASSERT_GT(start.prey, 0u);
            // From the first minute there are animals of every age.
            EXPECT_GT(start.young, 0u);
            EXPECT_GT(start.adult, 0u);
            EXPECT_GT(start.old, 0u);
            for (const auto& hour : curve) {
                EXPECT_GE(hour.prey * 2, start.prey);
                EXPECT_LE(hour.prey, start.prey * 2);
                EXPECT_LE(hour.predators, start.predators * 2 + 1);
                if (start.predators >= 4) {
                    EXPECT_GT(hour.predators, 0u);
                }
            }
            for (std::size_t i = 1; i < curve.size(); ++i) // no wave of deaths
                EXPECT_GE(curve[i].All() * 4, curve[i - 1].All() * 3) << "hour " << i;
        }
    }
}

TEST(AnimalPopulation, AnimalsAroundAPlayerOutliveTheirHunters) {
    const auto lives = ShippedLives();
    const auto ecology = ShippedEcology();
    // Real ticks are slow. LUMINUMBRA_LONG_POPULATION=1 runs every seed for six hours.
    const bool everything = std::getenv("LUMINUMBRA_LONG_POPULATION") != nullptr;
    const int hours = everything ? 6 : 2;
    const auto seeds = everything ? std::vector<std::uint32_t>{1u, 1337u, 90210u}
                                  : std::vector<std::uint32_t>{1337u};
    for (const auto seed : seeds) {
        SCOPED_TRACE(seed);
        if (everything) {
            Wildlife before("default", seed, 1);
            Print("before, both", "default", seed, RunBoth(before, {}, {}, 1));
        }
        Wildlife wildlife("default", seed, 1);
        const auto curve = RunBoth(wildlife, lives, ecology, hours);
        Print("after,  both", "default", seed, curve);
        ASSERT_GT(curve.front().prey, 0u);
        for (const auto& hour : curve) {
            EXPECT_GE(hour.prey * 2, curve.front().prey);
            EXPECT_LE(hour.prey, curve.front().prey * 2);
        }
    }
}

TEST(AnimalPopulation, ALastAnimalStillLeavesYoung) {
    const auto lives = ShippedLives();
    for (const bool female : {false, true}) {
        SCOPED_TRACE(female);
        Wildlife wildlife("default", 1337, kStretch);
        for (int step = 0; step < 8; ++step) // every region around the player opens
            wildlife.StepDistant(lives);
        entt::entity last = entt::null;
        std::vector<entt::entity> others;
        for (const auto e : wildlife.registry.view<C::CreatureRegionComponent>()) {
            const auto& genome = wildlife.registry.get<C::CreatureGenomeComponent>(e);
            if (last == entt::null && genome.female == female &&
                wildlife.Stage(e, lives) == A::LifeStage::Adult)
                last = e;
            else
                others.push_back(e);
        }
        ASSERT_TRUE(last != entt::null);
        for (const auto e : others)
            wildlife.registry.destroy(e);
        wildlife.registry.get<C::CreatureGenomeComponent>(last).reproduce_cooldown = 0;
        const auto kind = wildlife.registry.get<C::CreatureComponent>(last).species_id;
        for (int step = 0; step < 32; ++step)
            wildlife.StepDistant(lives);
        std::size_t born = 0;
        for (const auto e : wildlife.registry.view<C::CreatureComponent>()) {
            EXPECT_EQ(wildlife.registry.get<C::CreatureComponent>(e).species_id, kind);
            born += e != last;
        }
        EXPECT_EQ(born, 1u) << "one, and then the parent rests";
    }
}

TEST(AnimalPopulation, YoungFollowOnlyALivingParentUntilMaturity) {
    Wildlife world("default", 1, 1);
    const auto* kind = world.Species().FindByName("grovestrider");
    ASSERT_NE(kind, nullptr);
    if (!kind->growth)
        FAIL() << "Expected a growth profile";
    ASSERT_GT(kind->growth->follow_m, 0u);
    entt::registry r;
    const auto parent = r.create(), child = r.create();
    for (auto e : {parent, child}) {
        r.emplace<C::CreatureComponent>(e).species_id = kind->species_id();
        r.emplace<C::TransformComponent>(e).position = Vec3(0.0f);
        r.emplace<C::MortalComponent>(e).lifespan_ticks = 10000;
    }
    auto& genes = r.emplace<C::CreatureGenomeComponent>(child);
    const auto step = [&] {
        r.get<C::CreatureComponent>(child) = {};
        r.get<C::CreatureComponent>(child).species_id = kind->species_id();
        r.get<C::TransformComponent>(child).position = Vec3(0.0f);
        A::RunCreatureBrainSystemOnTick(
            r, 1.0f / 30, {}, nullptr, 0, 0, 0, true, &world.Species(), nullptr, false, {}, true);
        return r.get<C::TransformComponent>(child).position.x;
    };
    genes.parent = parent;
    for (const float x : {-40.0f, 40.0f}) {
        r.get<C::TransformComponent>(parent).position.x = x;
        EXPECT_GT(step() * x, 0);
    }
    auto& life = r.get<C::MortalComponent>(child);
    life.age_ticks = kind->growth->Maturity(life.lifespan_ticks);
    const auto adult = step();
    genes.parent = entt::null;
    EXPECT_FLOAT_EQ(step(), adult);
    life.age_ticks = 0;
    r.get<C::CreatureComponent>(parent).eaten = true;
    const auto alone = step();
    genes.parent = parent;
    EXPECT_FLOAT_EQ(step(), alone);
}

// A growing animal and its parent, and one tick of the brain with or without finite lives.
struct YoungAndParent {
    Wildlife world{"default", 1, 1};
    entt::registry r;
    entt::entity parent = entt::null, child = entt::null;
    const A::CreatureSpecies* kind = nullptr;

    YoungAndParent() {
        kind = world.Species().FindByName("grovestrider");
        if (!kind)
            throw std::runtime_error("Missing species for the parent and child");
        parent = r.create();
        child = r.create();
        for (auto e : {parent, child}) {
            r.emplace<C::CreatureComponent>(e).species_id = kind->species_id();
            r.emplace<C::TransformComponent>(e).position = Vec3(0.0f);
            r.emplace<C::MortalComponent>(e).lifespan_ticks = 10000;
        }
        r.emplace<C::CreatureGenomeComponent>(child).parent = parent;
        r.get<C::TransformComponent>(parent).position.x = 40.0f;
    }
    void Tick(bool natural_lives) {
        A::RunCreatureBrainSystemOnTick(r,
                                        1.0f / 30,
                                        {},
                                        nullptr,
                                        0,
                                        0,
                                        0,
                                        true,
                                        &world.Species(),
                                        nullptr,
                                        false,
                                        {},
                                        natural_lives);
    }
    void Age(std::uint32_t ticks) {
        r.get<C::MortalComponent>(child).age_ticks = ticks;
    }
};

TEST(AnimalPopulation, FinitelyLivedGrowthLeavesTheHistoricalSimulationAlone) {
    // Without finite lives there is no growth: a young animal moves as an adult does and does not
    // run to its parent, so a world recorded before growth existed replays the same.
    YoungAndParent young, adult;
    ASSERT_TRUE(young.kind->growth);
    const auto& growth = adult.kind->growth;
    if (!growth)
        FAIL() << "Expected a growth profile for the adult";
    adult.Age(growth->Maturity(10000));
    young.r.get<C::CreatureGenomeComponent>(young.child).parent = entt::null;
    adult.r.get<C::CreatureGenomeComponent>(adult.child).parent = entt::null;
    young.Tick(false);
    adult.Tick(false);
    const auto moved = young.r.get<C::TransformComponent>(young.child).position;
    EXPECT_EQ(moved, adult.r.get<C::TransformComponent>(adult.child).position);
    EXPECT_NE(moved, Vec3(0.0f));
    EXPECT_FLOAT_EQ(A::GrowthSpeedOf(young.r, young.child, &young.world.Species(), false), 1.0f);
    EXPECT_LT(A::GrowthSpeedOf(young.r, young.child, &young.world.Species(), true), 1.0f);
    // With a parent in view the animal still has no reason to turn toward it.
    YoungAndParent with_parent, alone;
    alone.r.get<C::CreatureGenomeComponent>(alone.child).parent = entt::null;
    with_parent.Tick(false);
    alone.Tick(false);
    EXPECT_EQ(with_parent.r.get<C::TransformComponent>(with_parent.child).position,
              alone.r.get<C::TransformComponent>(alone.child).position);
}

TEST(AnimalPopulation, TheBrainHandsOverAnAdultVelocityAndTheMotionHostScalesItOnce) {
    YoungAndParent young, adult;
    const auto& growth = adult.kind->growth;
    if (!growth)
        FAIL() << "Expected a growth profile for the adult";
    adult.Age(growth->Maturity(10000));
    for (auto* each : {&young, &adult}) {
        each->r.get<C::CreatureGenomeComponent>(each->child).parent = entt::null;
        each->r.emplace<C::CreaturePhysicsComponent>(each->child); // a character integrates it
        each->Tick(true);
    }
    const auto& y = young.r.get<C::CreatureComponent>(young.child);
    const auto& a = adult.r.get<C::CreatureComponent>(adult.child);
    ASSERT_NE(a.wish_x, 0.0f);
    EXPECT_FLOAT_EQ(y.wish_x, a.wish_x);
    EXPECT_FLOAT_EQ(y.wish_z, a.wish_z);
    const float stage = A::GrowthSpeedOf(young.r, young.child, &young.world.Species(), true);
    EXPECT_LT(stage, 1.0f);
    EXPECT_FLOAT_EQ(
        A::GrowthSpeedOf(adult.r, adult.child, &adult.world.Species(), true),
        growth->At(adult.r.get<C::MortalComponent>(adult.child).age_ticks, 10000).speed / 1000.0f);
}

TEST(AnimalPopulation, ARunningYoungAnimalGainsNoRestWhileItFollowsItsParent) {
    YoungAndParent world;
    auto& creature = world.r.get<C::CreatureComponent>(world.child);
    creature.energy = 0.02f; // tired enough to sleep
    creature.hunger = 0.95f; // hungry enough to graze
    world.Tick(true);
    const auto& after = world.r.get<C::CreatureComponent>(world.child);
    EXPECT_GT(world.r.get<C::TransformComponent>(world.child).position.x, 0.0f);
    EXPECT_EQ(after.last_action, static_cast<int>(A::CreatureAction::Wander));
    EXPECT_LT(after.energy, 0.02f) << "moving never rests";
    EXPECT_GE(after.hunger, 0.95f) << "moving never feeds";
}

TEST(AnimalPopulation, AStrikeCapsuleFollowsTheGrowthBodyThePhysicsAvatarHas) {
    Wildlife world("default", 1, 1);
    const auto* kind = world.Species().FindByName("grovestrider");
    ASSERT_NE(kind, nullptr);
    if (!kind->growth)
        FAIL() << "Expected a growth profile";
    C::MortalComponent life;
    life.lifespan_ticks = 10000;
    std::uint32_t last_mass = 0;
    for (const auto age : {0u, kind->growth->Maturity(life.lifespan_ticks), 9999u}) {
        life.age_ticks = age;
        const auto pose = A::SimGrowthOf(true, kind, &life);
        ASSERT_NE(pose.eye_mm, 0);
        const auto capsule = A::GrowthCapsuleOf(pose, 1.0, 40000.0);
        EXPECT_EQ(capsule.height_mm, pose.height_mm) << age;
        EXPECT_EQ(capsule.radius_mm, pose.radius_mm) << age;
        EXPECT_GT(capsule.mass_g, 0u) << age;
        if (age == 0) {
            last_mass = capsule.mass_g;
        } else if (age == kind->growth->Maturity(life.lifespan_ticks)) {
            EXPECT_GT(capsule.mass_g, last_mass) << "an adult weighs more than a young animal";
        }
    }
    // Without finite lives the pose is the neutral one and nothing changes.
    EXPECT_EQ(A::SimGrowthOf(false, kind, &life).eye_mm, 0);
}

TEST(AnimalPopulation, DistantGrowthUsesElapsedAgeAndReservesPredatorSquares) {
    const auto lives = ShippedLives();
    Wildlife world("default", 1337, 1);
    world.StepDistant(lives);
    auto& r = world.registry;
    std::map<entt::entity, std::uint32_t> ages;
    for (const auto e : r.view<C::CreatureRegionComponent>()) {
        auto& life = r.get<C::MortalComponent>(e);
        const auto* kind = world.Species().Find(r.get<C::CreatureComponent>(e).species_id);
        if (!kind || !kind->growth)
            FAIL() << "Expected a growth profile for the founder";
        const auto age = kind->growth->Maturity(life.lifespan_ticks) - 1;
        life.age_ticks = r.get<C::CreatureGenomeComponent>(e).age_ticks = age;
        ages.emplace(e, age);
        EXPECT_EQ(world.Stage(e, lives), A::LifeStage::Young);
    }
    ASSERT_FALSE(ages.empty());
    for (int i = 0; i < 32; ++i)
        world.StepDistant(lives);
    for (const auto& [e, age] : ages) {
        const auto& life = r.get<C::MortalComponent>(e);
        ASSERT_GT(life.age_ticks, age);
        EXPECT_EQ(world.Stage(e, lives), A::LifeStage::Adult);
        EXPECT_EQ(r.get<C::CreatureGenomeComponent>(e).age_ticks, life.age_ticks);
    }
    const auto& policy = world.Policy();
    ASSERT_TRUE(policy.Bounds());
    const auto id = C::CreatureSpeciesId16("gloomstalker");
    ASSERT_NE(policy.Find(id), nullptr);
    A::coarse_detail::Step mother{
        entt::null, 1, {0, 0}, id, *policy.Find(id), {}, 0, true, true, true};
    mother.elapsed = 1;
    A::coarse_detail::Pair pair{&mother, &mother, 62000, 31000, 0};
    A::DistantPopulation counts;
    policy.Arrive(counts, {0, 0}, true);
    EXPECT_FALSE(A::coarse_detail::PlaceBirth(
        pair, policy, counts, [](auto, auto, auto, auto&) { return false; }));
    ASSERT_TRUE(A::coarse_detail::PlaceBirth(pair, policy, counts, {}));
    EXPECT_EQ(A::DistantPolicy::SquareAt(pair.x_mm, pair.z_mm), (A::SquareKey{1, 0}));
}

// Animals born in a real tick and animals born in a distant step must both end a tick owned by a
// region, in a tier, with the parent their growth asks them to follow.
TEST(AnimalPopulation, BirthsInBothTiersKeepOwnershipTierAndParent) {
    auto lives = ShippedLives();
    for (auto* ticks : {&lives.maturity_ticks,
                        &lives.cooldown_ticks,
                        &lives.lifespan_min_ticks,
                        &lives.lifespan_max_ticks})
        *ticks /= kCompression;
    lives.courtship_ticks = 10;
    const auto ecology = ShippedEcology();
    Wildlife wildlife("default", 1337, 1);
    ASSERT_TRUE(wildlife.Policy().Bounds());
    // Open the regions and leave room in the near region (0, 0) with one mature pair of a
    // following species on valid ground so real-tick mating is exercised alongside distant steps.
    for (int i = 0; i < 8; ++i)
        wildlife.StepBoth(lives, ecology);
    {
        auto& r = wildlife.registry;
        std::map<std::uint16_t, std::vector<entt::entity>> by_species;
        std::vector<entt::entity> near_all;
        for (const auto e : r.view<C::CreatureComponent,
                                   C::CreatureRegionComponent,
                                   C::CreatureGenomeComponent>()) {
            const auto& owner = r.get<C::CreatureRegionComponent>(e);
            if (owner.owner_x == 0 && owner.owner_z == 0)
                near_all.push_back(e);
            if (A::DecompIsDead(r, e))
                continue;
            const auto& c = r.get<C::CreatureComponent>(e);
            const auto* kind = wildlife.Species().Find(c.species_id);
            if (!c.is_predator && kind && kind->growth && kind->growth->follow_m)
                by_species[c.species_id].push_back(e);
        }
        entt::entity mother = entt::null, father = entt::null;
        Vec3 home{};
        const auto ground = wildlife.BirthGround(lives);
        for (const auto& [sp, list] : by_species) {
            if (list.size() < 2)
                continue;
            for (float x = 32.0f; x <= 480.0f && mother == entt::null; x += 8.0f) {
                for (float z = 32.0f; z <= 480.0f && mother == entt::null; z += 8.0f) {
                    const float dx = x - 256.0f, dz = z - 256.0f;
                    float y = 0.0f;
                    if (dx * dx + dz * dz < 240.0f * 240.0f &&
                        ground(sp, x + 0.5f, z + lives.spawn_radius, y)) {
                        mother = list[0];
                        father = list[1];
                        home = {x, y, z};
                    }
                }
            }
            if (mother != entt::null)
                break;
        }
        for (const auto e : near_all) {
            if (e != mother && e != father)
                r.destroy(e);
        }
        ASSERT_TRUE(mother != entt::null);
        ASSERT_TRUE(father != entt::null);
        r.get<C::TransformComponent>(mother).position = home;
        r.get<C::TransformComponent>(father).position = home + Vec3(1.0f, 0.0f, 0.0f);
        for (const auto& [e, female] :
             std::array{std::pair{mother, true}, std::pair{father, false}}) {
            auto& owner = r.get<C::CreatureRegionComponent>(e);
            owner.owner_x = 0;
            owner.owner_z = 0;
            auto& g = r.get<C::CreatureGenomeComponent>(e);
            g.female = female;
            g.age_ticks = lives.lifespan_max_ticks / 2;
            g.reproduce_cooldown = 0;
            r.get<C::CreatureComponent>(e).hunger = 0.0f;
            r.get<C::CreatureComponent>(e).stamina = 1.0f;
            r.get<C::CreatureCoarseComponent>(e).tier = C::CreatureTier::Full;
            r.emplace_or_replace<C::CreaturePhysicsComponent>(e);
            if (auto* m = r.try_get<C::MortalComponent>(e)) {
                m->age_ticks = lives.lifespan_max_ticks / 2;
                m->lifespan_ticks = lives.lifespan_max_ticks;
            }
        }
    }
    std::set<entt::entity> known;
    std::size_t real = 0, distant = 0, followed_real = 0, followed_distant = 0;
    for (int step = 0; step < 6000 && (!followed_real || !followed_distant); ++step) {
        wildlife.StepBoth(lives, ecology);
        auto& r = wildlife.registry;
        for (const auto e : r.view<C::CreatureComponent, A::ReproductionBorn>()) {
            if (!known.insert(e).second)
                continue;
            // Mortal founders carry ReproductionBorn so their carcasses free capacity on death,
            // but only offspring (generation > 0) are births with a parent.
            if (r.get<C::CreatureGenomeComponent>(e).generation == 0)
                continue;
            const bool real_tick = wildlife.adopted.contains(e);
            ++(real_tick ? real : distant);
            ASSERT_TRUE((r.all_of<C::CreatureRegionComponent,
                                  C::CreatureCoarseComponent,
                                  C::SimulationIdentityComponent>(e)))
                << (real_tick ? "real tick" : "distant step");
            const auto& owner = r.get<C::CreatureRegionComponent>(e);
            EXPECT_EQ(owner.persistent_id, r.get<C::SimulationIdentityComponent>(e).id);
            const auto key =
                W::ActiveRegionLedger::region_at(r.get<C::TransformComponent>(e).position);
            EXPECT_EQ((W::RegionKey{owner.owner_x, owner.owner_z}), key);
            if (real_tick) {
                EXPECT_EQ(r.get<C::CreatureCoarseComponent>(e).tier, C::CreatureTier::Coarse)
                    << "bounded wildlife starts a newborn in the distant tier";
            }
            const auto* kind = wildlife.Species().Find(r.get<C::CreatureComponent>(e).species_id);
            if (!kind || !kind->growth || !kind->growth->follow_m)
                continue;
            const auto parent = r.get<C::CreatureGenomeComponent>(e).parent;
            ASSERT_TRUE(parent != entt::null && r.valid(parent))
                << (real_tick ? "real tick" : "distant step");
            EXPECT_EQ(r.get<C::CreatureComponent>(parent).species_id,
                      r.get<C::CreatureComponent>(e).species_id);
            ++(real_tick ? followed_real : followed_distant);
        }
    }
    EXPECT_GT(real, 0u) << "no birth in a real tick";
    EXPECT_GT(distant, 0u) << "no birth in a distant step";
    EXPECT_GT(followed_real, 0u);
    EXPECT_GT(followed_distant, 0u);
}

TEST(AnimalPopulation, BirthsStopWhenARegionIsFull) {
    Wildlife wildlife("default", 1, 1);
    const auto& policy = wildlife.Policy();
    const auto finch = C::CreatureSpeciesId16("glimmer_finch"); // three of the 21 founder places
    const auto room = [&](std::size_t herd, std::size_t region, std::size_t world) {
        A::DistantPopulation counts;
        counts.species[finch] = world;
        counts.regions[{0, 0}] = region;
        const A::RegionHerds herds{{{0, 0, finch}, herd}};
        return policy.RoomToBreed(counts, herds, finch, 0, 0);
    };
    EXPECT_TRUE(room(2, 6, 20));
    EXPECT_FALSE(room(2, 7, 20)) << "a third of the places is full";
    EXPECT_TRUE(room(2, 20, 5)) << "rare in the whole world";
    EXPECT_FALSE(room(2, 20, 6));
    EXPECT_TRUE(room(3, 6, 20));
    EXPECT_FALSE(room(4, 4, 4)) << "one herd takes no more than its share and one";
}

TEST(AnimalPopulation, TheSameSeedGivesTheSameLives) {
    const auto lives = ShippedLives();
    const auto run = [&](std::uint32_t seed) {
        Wildlife wildlife("default", seed, kStretch);
        RunDistant(wildlife, lives);
        std::vector<std::array<std::uint64_t, 3>> all;
        for (const auto e : wildlife.registry.view<C::CreatureRegionComponent>()) {
            const auto& mortal = wildlife.registry.get<C::MortalComponent>(e);
            all.push_back({wildlife.registry.get<C::CreatureRegionComponent>(e).persistent_id,
                           mortal.age_ticks,
                           mortal.lifespan_ticks});
        }
        std::ranges::sort(all);
        return all;
    };
    const auto first = run(7);
    ASSERT_FALSE(first.empty());
    EXPECT_EQ(first, run(7));
    EXPECT_NE(first, run(8));
}
} // namespace
