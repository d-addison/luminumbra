#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <entt/entt.hpp>

#include "../components/CombustionComponents.h"
#include "../components/CoreComponents.h"
#include "../components/CropLifecycleComponents.h"
#include "../components/DecayComponents.h"
#include "../components/DiseaseComponents.h"
#include "../components/FieldEmitterComponents.h"
#include "../components/GrazeableComponent.h"
#include "../components/IrrigationComponents.h"
#include "../components/MortalComponents.h"
#include "../components/PlantComponents.h"
#include "../components/PollinationComponents.h"
#include "../components/SoilComponents.h"
#include "../core/WaterComponents.h"

#include "systems/PlantGrowthSystem.h"

#include <bit>
#include <iomanip>
#include <locale>
#include <sstream>

namespace luminumbra::foliage {
struct PlantHashScratch {
    std::vector<entt::entity> order;
    std::vector<entt::entity> scratch;
};

namespace plant_projection_detail {
namespace C = ::Luminumbra::Components;

// Stream FNV-1a over fixed-width little-endian values. A byte for every
// component version (0 = absent) distinguishes opt-out from default state.
struct Projection {
    std::uint64_t hash = 14695981039346656037ull;

    void Byte(std::uint8_t value) {
        hash = (hash ^ value) * 1099511628211ull;
    }
    template<class T>
    void Add(T value) {
        if constexpr (std::is_same_v<T, float>) {
            if (!std::isfinite(value))
                throw std::invalid_argument("Non-finite plant checkpoint field");
            Add(std::bit_cast<std::uint32_t>(value));
        } else if constexpr (std::is_same_v<T, bool>) {
            Byte(value ? 1 : 0);
        } else {
            static_assert(std::is_integral_v<T>);
            const auto bits = static_cast<std::make_unsigned_t<T>>(value);
            for (unsigned shift = 0; shift < sizeof(T) * 8; shift += 8)
                Byte(static_cast<std::uint8_t>(bits >> shift));
        }
    }
    template<class... T>
    void Fields(T... values) {
        (Add(values), ...);
    }
    template<class T>
    const T* Component(const entt::registry& reg, entt::entity e) {
        const auto* component = reg.try_get<const T>(e);
        Byte(component ? 1 : 0);
        return component;
    }
    void Plant(const entt::registry& reg, entt::entity e, std::uint64_t next_id) {
        const auto id = RequirePlantSimulationId(reg, e);
        if (id >= next_id ||
            !reg.all_of<C::TransformComponent, C::PlantGenomeComponent, C::PlantGrowthComponent>(e))
            throw std::invalid_argument("Incomplete or unallocated plant checkpoint");
        Add(id);
        const auto& position = Component<C::TransformComponent>(reg, e)->position;
        Fields(position.x, position.y, position.z);
        for (float gene : Component<C::PlantGenomeComponent>(reg, e)->genes)
            Add(gene);
        const auto& growth = *Component<C::PlantGrowthComponent>(reg, e);
        Fields(growth.species_id,
               growth.stage,
               growth.quality,
               growth.growth_points,
               growth.stress_points,
               growth.tended,
               growth.planted_tick,
               growth.last_tick);
        if (const auto* c = Component<C::SoilFeederComponent>(reg, e))
            Fields(c->uptake, c->absorbed);
        if (const auto* c = Component<C::PlantHealthComponent>(reg, e))
            Fields(c->infection, c->resistance, c->state, c->infected_ticks);
        if (const auto* c = Component<C::PollinationComponent>(reg, e)) {
            Fields(c->pollinated, c->last_pollen_tick, c->crosses);
            for (float gene : c->next_genome.genes)
                Add(gene);
        }
        if (const auto* c = Component<C::CropLifecycleComponent>(reg, e))
            Fields(c->perennial, c->ripe_ticks, c->lifespan_ticks, c->generations, c->species_id);
        if (const auto* c = Component<C::PlantRegionComponent>(reg, e)) {
            if (c->persistent_id != id)
                throw std::invalid_argument("Conflicting plant checkpoint identities");
            Fields(c->owner_x, c->owner_z, c->region_stamp);
        }
        Add(reg.all_of<C::PollinationTag>(e));
        if (const auto* c = Component<C::CombustibleComponent>(reg, e))
            Fields(c->fuel_milli,
                   c->moisture_milli,
                   c->burn_state,
                   c->burn_ticks_remaining,
                   c->ignition_radius);
        if (const auto* c = Component<C::MortalComponent>(reg, e))
            Fields(c->age_ticks, c->lifespan_ticks, c->dead);
        if (const auto* c = Component<C::GrazeableComponent>(reg, e))
            Fields(c->biomass, c->last_grazed_tick);
        if (const auto* c = Component<C::WaterSourceComponent>(reg, e))
            Add(c->output);
        if (const auto* c = Component<C::IgnitionSourceComponent>(reg, e))
            Fields(c->radius, c->intensity);
        if (const auto* c = Component<C::FlowingWaterSourceComponent>(reg, e))
            Add(c->flow_rate);
        if (const auto* c = Component<C::DecayComponent>(reg, e))
            Fields(
                c->decay_ticks, c->decay_duration, c->nutrient_released_milli, c->fully_decomposed);
        if (const auto* c = Component<C::FieldEmitterComponent>(reg, e))
            Fields(static_cast<std::int32_t>(c->channel),
                   c->rate_raw_per_tick,
                   static_cast<std::int32_t>(c->radius_cells));
    }
};
} // namespace plant_projection_detail

inline std::string
PlantProjection(const entt::registry& registry, std::uint64_t next_id, PlantHashScratch& scratch) {
    const auto plants = registry.view<const ::Luminumbra::Components::PlantTag>();
    // The unused initial stream is neutral in the existing composite hash slot.
    if (plants.empty() && next_id == 1)
        return {};
    scratch.order.assign(plants.begin(), plants.end());
    OrderPlantsBySimulationIdentity(registry, scratch.order, scratch.scratch);
    plant_projection_detail::Projection projection;
    for (char ch : std::string_view("plant:v2:"))
        projection.Byte(static_cast<std::uint8_t>(ch));
    projection.Fields(next_id, static_cast<std::uint32_t>(scratch.order.size()));
    for (auto e : scratch.order)
        projection.Plant(registry, e, next_id);
    std::ostringstream text;
    text.imbue(std::locale::classic());
    text << std::hex << std::setfill('0') << std::setw(16) << projection.hash;
    return text.str();
}
} // namespace luminumbra::foliage
