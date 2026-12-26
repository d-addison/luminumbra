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
        : m_seed(seed) {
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
        m_terrain = std::make_unique<Systems::SHIELD_WorldSystem>(
            nullptr, nullptr, m_params, static_cast<int>(seed));
    }

    [[nodiscard]] const A::CreatureSpeciesRegistry& Species() const {
        return *m_params.worldgen_dependencies->species_table;
    }

    // Opens regions around the player and settles each one once, as a session does.
    void Schedule(const A::ReproductionTuning& lives, C::CreatureTier tier) {
        const std::array<Vec3, 1> player{Vec3(256, 0, 256)};
        ++tick;
        const auto& plan = ledger.schedule(W::WorldClock(tick), player);
        const W::WildlifeGround ground(*m_terrain, Species(), *m_policy);
        for (const auto key : plan.activations) {
            if (tier == C::CreatureTier::Full && key != W::RegionKey{0, 0})
                continue;
            if (!m_settled.insert(key).second)
                continue;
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
                Settle(key, founder, lives, tier);
        }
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
            switch (A::LifeStageOf(registry, e, lives)) {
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

    void StepDistant(const A::ReproductionTuning& lives) {
        Schedule(lives, C::CreatureTier::Coarse);
        const W::WildlifeGround ground(*m_terrain, Species(), *m_policy);
        A::CreatureTickAdmission admission;
        admission.Capture(registry, {}, &ledger);
        m_work.clear();
        A::StepCoarseCreatures(registry,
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
                               });
        // A carcass lasts half a minute, which is no time at all in compressed time.
        for (const auto e : registry.view<C::DecayComponent>())
            registry.get<C::DecayComponent>(e).decay_duration = 1;
        A::CleanupNewbornCarcasses(registry);
    }

    // Every animal of the player's own region, awake and on flat open ground.
    void StepNear(const A::ReproductionTuning& lives, const A::EcologyTuning& ecology) {
        constexpr float dt = 1.0f / 30.0f;
        Schedule(lives, C::CreatureTier::Full);
        A::CreatureTickAdmission admission;
        admission.Capture(registry, {}, &ledger);
        A::RunCreatureBrainSystemOnTick(
            registry, dt, ecology, nullptr, 0.0f, 0.0f, 0.0f, true, &Species(), &admission, true);
        A::RunMateSeekingOnTick(registry, lives, &admission, true);
        for (const auto e : registry.view<C::CreatureComponent>()) {
            const auto& creature = registry.get<C::CreatureComponent>(e);
            if (A::DecompIsDead(registry, e))
                continue;
            auto& at = registry.get<C::TransformComponent>(e).position;
            at.x = std::clamp(at.x + creature.wish_x * dt, 1.0f, 511.0f);
            at.z = std::clamp(at.z + creature.wish_z * dt, 1.0f, 511.0f);
        }
        A::RunMatingResolveOnTick(
            registry, tick, m_seed, lives, &Species(), &admission, &ledger, m_policy.get());
        A::RunLifespanOnTick(registry, tick, {}, &admission);
        A::RunHerdAlarmOnTick(registry, dt, &admission);
        A::RunDecompositionOnTick(registry, tick, &admission);
        A::CleanupNewbornCarcasses(registry);
        for (const auto e : registry.view<C::CreatureRegionComponent>())
            registry.get<C::CreatureRegionComponent>(e).region_stamp = tick;
        for (const auto e :
             registry.view<C::CreatureComponent>(entt::exclude<C::CreaturePhysicsComponent>))
            registry.emplace<C::CreaturePhysicsComponent>(e);
    }

    entt::registry registry;
    W::ActiveRegionLedger ledger;
    std::uint64_t tick = 0;

private:
    void Settle(W::RegionKey key,
                const W::RegionPopulator::Founder& founder,
                const A::ReproductionTuning& lives,
                C::CreatureTier tier) {
        std::uint64_t id = 0;
        if (!ledger.allocate_creature_id(key, m_policy->Identity(), id))
            throw std::runtime_error("no identity");
        std::optional<A::StartingLife> life;
        if (lives.NaturalLifetimes()) {
            const W::RegionRng rng(m_seed, key, W::RegionRngTag::Lifetimes, tick, id);
            life = A::DrawStartingLife(lives, rng.draw(0));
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
        coarse.tier = tier;
        coarse.x_mm = static_cast<std::int64_t>(founder.position.x * 1000.0f);
        coarse.y_mm = static_cast<std::int64_t>(founder.position.y * 1000.0f);
        coarse.z_mm = static_cast<std::int64_t>(founder.position.z * 1000.0f);
    }

    std::uint32_t m_seed;
    std::shared_ptr<const A::DistantPolicy> m_policy;
    Systems::TerrainGenParams m_params;
    std::unique_ptr<Systems::SHIELD_WorldSystem> m_terrain;
    std::set<W::RegionKey> m_settled;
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

Curve RunNear(Wildlife& wildlife,
              const A::ReproductionTuning& lives,
              const A::EcologyTuning& ecology,
              int hours) {
    Curve curve;
    wildlife.StepNear(lives, ecology);
    curve.push_back(wildlife.Count(lives));
    for (int hour = 1; hour <= hours; ++hour) {
        while (wildlife.tick < static_cast<std::uint64_t>(hour) * kHour)
            wildlife.StepNear(lives, ecology);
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

TEST(AnimalPopulation, AnimalsBesideAPlayerOutliveTheirHunters) {
    const auto lives = ShippedLives();
    const auto ecology = ShippedEcology();
    constexpr int kNearHours = 6;
    for (const std::uint32_t seed : {1u, 1337u, 90210u}) {
        SCOPED_TRACE(seed);
        {
            Wildlife before("default", seed, 1);
            Print("before, near", "default", seed, RunNear(before, {}, {}, 1));
        }
        Wildlife wildlife("default", seed, 1);
        const auto curve = RunNear(wildlife, lives, ecology, kNearHours);
        Print("after,  near", "default", seed, curve);
        ASSERT_GT(curve.front().prey, 0u);
        for (const auto& hour : curve) {
            EXPECT_GE(hour.prey * 2, curve.front().prey);
            EXPECT_LE(hour.prey, curve.front().prey * 2);
        }
    }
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
