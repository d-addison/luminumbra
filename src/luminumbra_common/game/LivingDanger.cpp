#include "../world/LivingDanger.h"

#include "../components/CombustionComponents.h"
#include "../components/CoreComponents.h"
#include "../components/CropLifecycleComponents.h"
#include "../components/DiseaseComponents.h"
#include "../components/PlantComponents.h"
#include "../core/DeterministicRng.h"
#include "../systems/FuelBedSystem.h"
#include "../systems/PlantDiseaseSystem.h"
#include "../systems/PlantGrowthSystem.h"
#include "../systems/WeatherSystem.h"
#include "../world/GameSession.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Luminumbra::world {
namespace {

using namespace Components;
namespace fol = luminumbra::foliage;

constexpr auto kLastStage = static_cast<std::uint32_t>(PlantStage::Fruiting);
constexpr float kStrikeReach = 8.0f; // the widest strike of the fire system
constexpr float kFireReach = 4.0f;   // beyond the widest flame below
constexpr float kCell = 8.0f;        // no reach is wider than a cell

struct Plant {
    std::uint64_t id = 0;
    entt::entity entity = entt::null;
    glm::vec3 position{0.0f};
};

glm::vec3 PositionOf(const TransformComponent& transform) {
    return {transform.position.x, transform.position.y, transform.position.z};
}

// Every plant that satisfies `accept`, ascending by id. Props burn by their own rules.
template<typename... With, typename Accept>
std::vector<Plant> Plants(const entt::registry& registry, Accept accept) {
    std::vector<Plant> plants;
    const auto view = registry.view<const PlantTag,
                                    const PlantGrowthComponent,
                                    const PlantGenomeComponent,
                                    const TransformComponent,
                                    const With...>(entt::exclude<PropCombustionComponent>);
    for (const auto entity : view) {
        const auto position = PositionOf(view.template get<const TransformComponent>(entity));
        if (accept(entity, position))
            plants.push_back({fol::PlantSimulationId(registry, entity), entity, position});
    }
    std::ranges::sort(plants, {}, &Plant::id);
    return plants;
}

// Plants within `reach` metres on the ground of any centre. Each plant costs one lookup, and
// only those in a cell beside a centre are measured.
std::vector<Plant>
PlantsNear(const entt::registry& registry, std::span<const glm::vec3> centres, float reach) {
    using Cell = std::pair<std::int64_t, std::int64_t>;
    const auto cell = [](const glm::vec3& at) {
        return Cell{static_cast<std::int64_t>(std::floor(at.x / kCell)),
                    static_cast<std::int64_t>(std::floor(at.z / kCell))};
    };
    std::vector<Cell> cells;
    cells.reserve(centres.size() * 9);
    for (const auto& centre : centres) {
        const auto [x, z] = cell(centre);
        for (std::int64_t dx = -1; dx <= 1; ++dx)
            for (std::int64_t dz = -1; dz <= 1; ++dz)
                cells.emplace_back(x + dx, z + dz);
    }
    std::ranges::sort(cells);
    cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
    return Plants<>(registry, [&](entt::entity, const glm::vec3& at) {
        return std::ranges::binary_search(cells, cell(at)) &&
               std::ranges::any_of(centres, [&](const glm::vec3& centre) {
                   const float x = at.x - centre.x;
                   const float z = at.z - centre.z;
                   return x * x + z * z <= reach * reach;
               });
    });
}

std::uint32_t StageOf(const entt::registry& registry, entt::entity plant) {
    return (std::min)(std::uint32_t{registry.get<PlantGrowthComponent>(plant).stage}, kLastStage);
}

// Bigger plants hold more fuel, burn longer and reach further. Soaked ones cannot burn.
void Fuel(entt::registry& registry, const Plant& plant, const LivingDanger::Wetness& wetness) {
    const auto stage = StageOf(registry, plant.entity);
    const auto wet = (std::min)(wetness(plant.position), 1000u);
    auto& fuel = registry.get_or_emplace<CombustibleComponent>(plant.entity);
    fuel.moisture_milli = static_cast<std::uint16_t>(wet);
    fuel.fuel_milli = static_cast<std::uint16_t>(
        wet >= LivingDanger::kSoakedMilli ? 0 : 150 + 850 * stage / kLastStage);
    fuel.ignition_radius =
        1.5f + 2.0f * (static_cast<float>(stage) / static_cast<float>(kLastStage));
}

struct FuelCount {
    std::size_t fuelled = 0;  // burning or could catch fire
    std::size_t scorched = 0; // the same plus the burnt

    [[nodiscard]] bool Full() const {
        return fuelled >= LivingDanger::kMaxFuelled || scorched >= LivingDanger::kMaxScorched;
    }
};

FuelCount CountFuel(const entt::registry& registry) {
    FuelCount count;
    const auto view = registry.view<const PlantTag, const CombustibleComponent>(
        entt::exclude<PropCombustionComponent>);
    for (const auto entity : view) {
        ++count.scorched;
        if (view.get<const CombustibleComponent>(entity).state() != BurnState::Burnt)
            ++count.fuelled;
    }
    return count;
}

// Fuels the plants in order until a cap is reached. Those that already carry fuel keep it
// and take the present wetness.
void FuelAll(entt::registry& registry,
             std::span<const Plant> plants,
             const LivingDanger::Wetness& wetness) {
    auto count = CountFuel(registry);
    for (const auto& plant : plants) {
        if (const auto* fuel = registry.try_get<const CombustibleComponent>(plant.entity)) {
            if (fuel->state() != BurnState::Unburnt)
                continue;
        } else {
            if (count.Full())
                continue;
            ++count.fuelled;
            ++count.scorched;
        }
        Fuel(registry, plant, wetness);
    }
}

PlantDiseaseState StateOf(const PlantHealthComponent& health) {
    return static_cast<PlantDiseaseState>(health.state);
}

// The dead plant is gone, and its place grows a new one of the same kind.
void Resprout(entt::registry& registry, entt::entity plant) {
    auto& growth = registry.get<PlantGrowthComponent>(plant);
    growth.stage = static_cast<std::uint8_t>(PlantStage::Seed);
    growth.growth_points = 0;
    growth.stress_points = 0;
    growth.quality = 100;
    growth.tended = 0;
    registry.patch<PlantGrowthComponent>(plant);
    if (auto* crop = registry.try_get<CropLifecycleComponent>(plant))
        crop->ripe_ticks = 0;
    registry.remove<CombustibleComponent, PlantHealthComponent>(plant);
}

// Hardy and tended plants resist. While the rule is off every plant recovers.
std::uint16_t Resistance(const entt::registry& registry, entt::entity plant, bool may_die) {
    const float hardy = registry.get<PlantGenomeComponent>(plant).gene(PlantGene::Hardiness);
    std::uint32_t resistance = 200;
    if (hardy > 0.0f)
        resistance += static_cast<std::uint32_t>((std::min)(hardy, 1.0f) * 300.0f);
    if (registry.get<PlantGrowthComponent>(plant).tended != 0)
        resistance += 200;
    if (!may_die)
        resistance = (std::max)(resistance, std::uint32_t{fol::kRecoverResistance});
    return static_cast<std::uint16_t>(resistance);
}

std::uint64_t
Draw(std::uint64_t seed, std::string_view stream, std::uint64_t entity, std::uint64_t tick) {
    return luminumbra::core::DeterministicRng::for_module(
               seed, LivingDanger::kModule, stream, entity, tick)
        .next_u64();
}

// Now and then a sickness starts in one living plant. Only crowded plants fall sick by
// themselves; wet ground makes it likelier and care less likely.
void StartOutbreak(entt::registry& registry,
                   std::uint64_t seed,
                   std::uint64_t tick,
                   bool may_die,
                   const LivingDanger::Wetness& wetness) {
    const auto plants = Plants<>(registry, [&](entt::entity plant, const glm::vec3&) {
        return !fol::PlantStandsDead(registry, plant);
    });
    const Plant* chosen = nullptr;
    std::uint64_t lowest = std::numeric_limits<std::uint64_t>::max();
    for (const auto& plant : plants) {
        const auto draw = Draw(seed, "outbreak.plant", plant.id, tick);
        if (!chosen || draw < lowest) {
            chosen = &plant;
            lowest = draw;
        }
    }
    if (!chosen)
        return;
    std::uint32_t neighbours = 0;
    for (const auto& plant : plants) {
        const float x = plant.position.x - chosen->position.x;
        const float z = plant.position.z - chosen->position.z;
        if (plant.entity != chosen->entity &&
            x * x + z * z < fol::kDiseaseRadius * fol::kDiseaseRadius)
            ++neighbours;
    }
    if (neighbours < 2)
        return;
    std::uint32_t chance_milli = 4 * (std::min)(neighbours, 8u);
    if (wetness(chosen->position) >= LivingDanger::kSoakedMilli)
        chance_milli *= 2;
    if (registry.get<PlantGrowthComponent>(chosen->entity).tended != 0)
        chance_milli /= 2;
    if (Draw(seed, "outbreak.start", 0, tick) % 1000 >= chance_milli)
        return;
    registry.emplace_or_replace<PlantHealthComponent>(
        chosen->entity,
        PlantHealthComponent{.infection = fol::kInfectThreshold,
                             .resistance = Resistance(registry, chosen->entity, may_die),
                             .state = static_cast<std::uint8_t>(PlantDiseaseState::Infected)});
}

// Exposes the plants around the sick ones, and clears the traces when none is sick any more.
void SpreadSickness(entt::registry& registry, bool may_die) {
    std::size_t exposed = 0;
    std::size_t total = 0;
    std::vector<glm::vec3> sick;
    const auto held =
        Plants<PlantHealthComponent>(registry, [&](entt::entity plant, const glm::vec3& position) {
            const auto state = StateOf(registry.get<const PlantHealthComponent>(plant));
            ++total;
            exposed += state != PlantDiseaseState::Dead;
            if (state == PlantDiseaseState::Infected)
                sick.push_back(position);
            return state == PlantDiseaseState::Healthy || state == PlantDiseaseState::Recovered;
        });
    if (sick.empty()) {
        for (const auto& plant : held)
            registry.remove<PlantHealthComponent>(plant.entity);
        return;
    }
    for (const auto& plant : PlantsNear(registry, sick, fol::kDiseaseRadius)) {
        if (exposed >= LivingDanger::kMaxExposed || total >= LivingDanger::kMaxWithered)
            break;
        if (registry.all_of<PlantHealthComponent>(plant.entity) ||
            fol::PlantStandsDead(registry, plant.entity))
            continue;
        registry.emplace<PlantHealthComponent>(
            plant.entity,
            PlantHealthComponent{.resistance = Resistance(registry, plant.entity, may_die)});
        ++exposed;
        ++total;
    }
}

// Withered plants count their days in infected_ticks, which the disease system leaves alone.
void RegrowWithered(entt::registry& registry) {
    const auto withered =
        Plants<PlantHealthComponent>(registry, [&](entt::entity plant, const glm::vec3&) {
            auto& health = registry.get<PlantHealthComponent>(plant);
            return StateOf(health) == PlantDiseaseState::Dead &&
                   ++health.infected_ticks >= fol::kSickTicks + LivingDanger::kRegrowTicks;
        });
    for (const auto& plant : withered)
        Resprout(registry, plant.entity);
}

std::uint32_t Milli(float rain) {
    return luminumbra::sim::QuantizeFuelBedEnvironment(rain, 0.0f, glm::vec2(0.0f)).rain_milli;
}

// Lasting rain counts in full. A storm cell passes in seconds, so its own rain counts a
// quarter: a strike can light dry plants under the storm that brought it.
std::uint32_t WetnessAt(const GameSession& session, const glm::vec3& at) {
    const Vec3 position(at.x, at.y, at.z);
    auto wet =
        static_cast<std::uint32_t>(std::clamp(session.GetFoliageMoisture(position), 0, 1000));
    if (const auto* weather = session.GetWeatherSystem()) {
        const auto rain = weather->RainAt(position);
        const auto lasting = Milli(rain.sustained);
        wet += lasting + ((std::max)(Milli(rain.total), lasting) - lasting) / 4;
    }
    return (std::min)(wet, 1000u);
}

Commands::Definition WildfireCommand(LivingDanger* danger) {
    Commands::Definition command;
    command.name = "danger.wildfire";
    command.description = "Whether lightning lights plants and fire spreads in this world: 1 or 0";
    command.arguments = {{.name = "allowed",
                          .type = Commands::ArgumentType::Float,
                          .minimum = 0.0f,
                          .maximum = 1.0f}};
    command.authority = Commands::Authority::Authoritative;
    command.state = danger;
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        const float allowed = std::get<float>(invocation.arguments[0]);
        if (allowed != std::floor(allowed))
            return {Commands::Status::InvalidInput, "Give 1 to allow wildfire or 0 to stop it"};
        static_cast<LivingDanger*>(state)->AllowWildfire(allowed > 0.0f);
        return {Commands::Status::Ok,
                allowed > 0.0f ? "Wildfire is on in this world" : "Wildfire is off in this world"};
    };
    return command;
}

} // namespace

PlantCondition PlantConditionOf(const entt::registry& registry, entt::entity plant) {
    const auto* fuel = registry.try_get<const CombustibleComponent>(plant);
    if (fuel && fuel->state() == BurnState::Burnt)
        return PlantCondition::Burnt;
    if (fuel && fuel->state() == BurnState::Burning)
        return PlantCondition::Burning;
    if (const auto* health = registry.try_get<const PlantHealthComponent>(plant)) {
        if (StateOf(*health) == PlantDiseaseState::Dead)
            return PlantCondition::Withered;
        if (StateOf(*health) == PlantDiseaseState::Infected)
            return PlantCondition::Sick;
    }
    return PlantCondition::Living;
}

void CollectWildFires(const entt::registry& registry, std::vector<WildFire>& fires) {
    fires.clear();
    const auto burning =
        Plants<CombustibleComponent>(registry, [&](entt::entity plant, const glm::vec3&) {
            return registry.get<const CombustibleComponent>(plant).state() == BurnState::Burning;
        });
    for (const auto& plant : burning)
        fires.push_back(
            {plant.id, plant.position, 300 + 700 * StageOf(registry, plant.entity) / kLastStage});
}

LivingDanger::LivingDanger() {
    m_fires.reserve(kMaxFuelled);
}

bool LivingDanger::Register(SessionModuleHost& session, std::string& error) {
    const auto result = session.RegisterModule(kModule, Module());
    if (result != SessionModuleResult::Ok)
        error = "The living danger could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

void LivingDanger::AllowWildfire(bool allowed) {
    m_put_out = m_put_out || (m_wildfire && !allowed);
    m_wildfire = allowed;
}

void LivingDanger::PrepareStrikes(entt::registry& registry,
                                  std::span<const glm::vec3> strikes,
                                  const Wetness& wetness) const {
    if (m_wildfire && !strikes.empty())
        FuelAll(registry, PlantsNear(registry, strikes, kStrikeReach), wetness);
}

void LivingDanger::Burn(entt::registry& registry, std::uint64_t tick, const Wetness& wetness) {
    const bool scan = tick % kScanTicks == 0;
    const bool put_out = std::exchange(m_put_out, false) && !m_wildfire;
    std::vector<glm::vec3> burning;
    const auto fuelled =
        Plants<CombustibleComponent>(registry, [](entt::entity, const glm::vec3&) { return true; });
    for (const auto& plant : fuelled) {
        auto& fuel = registry.get<CombustibleComponent>(plant.entity);
        if (fuel.state() == BurnState::Burnt) {
            // The fire system leaves burnt plants alone, so their countdown lives here.
            if (fuel.burn_ticks_remaining == 0)
                fuel.burn_ticks_remaining = kRegrowTicks;
            else if (--fuel.burn_ticks_remaining == 0)
                Resprout(registry, plant.entity);
            continue;
        }
        if (put_out) {
            registry.remove<CombustibleComponent>(plant.entity);
            continue;
        }
        if (!m_wildfire || fuel.state() != BurnState::Burning)
            continue;
        if (fuel.fuel_milli != 0) {
            // Newly lit. Its fuel becomes 7 to 20 seconds of flame.
            fuel.burn_ticks_remaining = 150 + fuel.fuel_milli * 45u / 100u;
            fuel.fuel_milli = 0;
        }
        if (scan && wetness(plant.position) >= kSoakedMilli) {
            fuel.set_state(BurnState::Unburnt);
            fuel.burn_ticks_remaining = 0;
        } else {
            burning.push_back(plant.position);
        }
    }
    if (!m_wildfire || !scan || fuelled.empty())
        return;
    const auto beside = PlantsNear(registry, burning, kFireReach);
    for (const auto& plant : fuelled) {
        const auto* fuel = registry.try_get<const CombustibleComponent>(plant.entity);
        if (fuel && fuel->state() == BurnState::Unburnt &&
            !std::ranges::binary_search(beside, plant.id, {}, &Plant::id))
            registry.remove<CombustibleComponent>(plant.entity);
    }
    FuelAll(registry, beside, wetness);
}

void LivingDanger::Complete(entt::registry& registry,
                            std::uint64_t world_seed,
                            std::uint64_t tick,
                            const Wetness& wetness) {
    if (registry.view<const CombustibleComponent>().empty()) {
        m_put_out = false;
        m_fires.clear();
    } else {
        Burn(registry, tick, wetness);
        CollectWildFires(registry, m_fires);
    }
    if (!registry.view<const PlantHealthComponent>().empty()) {
        RegrowWithered(registry);
        if (tick % kScanTicks == 0)
            SpreadSickness(registry, m_wildfire);
    }
    // One outbreak at a time.
    if (tick != 0 && tick % kOutbreakTicks == 0 &&
        Plants<PlantHealthComponent>(registry, [&](entt::entity plant, const glm::vec3&) {
            return StateOf(registry.get<const PlantHealthComponent>(plant)) ==
                   PlantDiseaseState::Infected;
        }).empty())
        StartOutbreak(registry, world_seed, tick, m_wildfire, wetness);
}

ComponentCodec LivingDanger::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes = 1 + ComponentCodec::kRecordOverheadBytes;
    // One record while the rule is on, and none in any other world.
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        if (static_cast<const LivingDanger*>(state)->m_wildfire)
            out.push_back({1, std::string(1, '\1')});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        if (records.empty() ||
            (records.size() == 1 && records[0].entity == 1 && records[0].bytes == "\1"))
            return true;
        reason = "impossible wildfire rule";
        return false;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<LivingDanger*>(state);
            own.m_wildfire = !records.empty();
            own.m_put_out = false;
            own.m_fires.clear();
        };
    return codec;
}

SessionModule LivingDanger::Module() {
    SessionModule module;
    module.state = this;
    module.reports_plant_edits = true;
    module.components = {Codec()};
    module.tasks = {
        // The strikes of this tick are known, and the plants are not staged yet.
        {.id = "danger.strikes",
         .phase = "Fields",
         .state = this,
         .run =
             [](void* state, const SessionTaskContext& context) {
                 const auto& own = *static_cast<const LivingDanger*>(state);
                 const GameSession& session = context.session;
                 const auto* weather = session.GetWeatherSystem();
                 if (!own.m_wildfire || !weather)
                     return;
                 std::vector<glm::vec3> strikes;
                 for (const auto& strike : weather->StrikesThisTick())
                     strikes.emplace_back(strike.world_x, 0.0f, strike.world_z);
                 own.PrepareStrikes(context.registry, strikes, [&](const glm::vec3& at) {
                     return WetnessAt(session, at);
                 });
             }},
        // Components may only come and go on the live registry, so after the publication.
        {.id = "danger.complete",
         .phase = "Completion",
         .state = this,
         .run = [](void* state, const SessionTaskContext& context) {
             const GameSession& session = context.session;
             static_cast<LivingDanger*>(state)->Complete(
                 context.registry, context.world_seed, context.tick, [&](const glm::vec3& at) {
                     return WetnessAt(session, at);
                 });
         }}};
    // The component and the plants hold all state, and a checkpoint already carries both.
    module.checkpoint = SessionModuleState{.version = 1,
                                           .max_bytes = 1,
                                           .state = this,
                                           .capture =
                                               [](const void*, std::string& bytes) {
                                                   bytes.clear();
                                                   return true;
                                               },
                                           .restore =
                                               [](void*, std::string_view bytes) {
                                                   return bytes.empty();
                                               }};
    module.commands = {WildfireCommand(this)};
    return module;
}

} // namespace Luminumbra::world
