#pragma once

// Plant v2 projects simulation state only. Authoritative identity is independent
// of optional regional ownership and of the registry's allocation history.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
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
#include "../ecs/EntitySnapshot.h"
#include "../simulation/SimulationIdentity.h"
#include "../world/GroundObjectStore.h"

#include "../game/PlantProjection.h"
#include "../game/PlantSnapshot.h"

namespace luminumbra::foliage {

using ::Luminumbra::simulation::PlantIdentitySource;

namespace pp_detail {
inline nlohmann::json
GenesToJson(const std::array<float, ::Luminumbra::Components::kPlantGeneCount>& g) {
    nlohmann::json a = nlohmann::json::array();
    for (float v : g)
        a.push_back(v);
    return a;
}
inline void GenesFromJson(const nlohmann::json& a,
                          std::array<float, ::Luminumbra::Components::kPlantGeneCount>& g) {
    for (std::size_t i = 0; i < g.size() && i < a.size(); ++i)
        g[i] = a[i].get<float>();
}
inline void ProjectOptionalComponents(const entt::registry& reg,
                                      entt::entity entity,
                                      ::Luminumbra::Ecs::EntitySnapshotRecord& record) {
    namespace C = ::Luminumbra::Components;
    if (const auto* value = reg.try_get<const C::FlowingWaterSourceComponent>(entity))
        record.components.push_back({"FlowingWaterSource", {{"flow_rate", value->flow_rate}}});
    if (const auto* value = reg.try_get<const C::DecayComponent>(entity))
        record.components.push_back({"Decay",
                                     {{"decay_ticks", value->decay_ticks},
                                      {"decay_duration", value->decay_duration},
                                      {"nutrient_released_milli", value->nutrient_released_milli},
                                      {"fully_decomposed", value->fully_decomposed}}});
    if (const auto* value = reg.try_get<const C::FieldEmitterComponent>(entity))
        record.components.push_back({"FieldEmitter",
                                     {{"channel", value->channel},
                                      {"rate_raw_per_tick", value->rate_raw_per_tick},
                                      {"radius_cells", value->radius_cells}}});
    if (reg.all_of<C::PollinationTag>(entity))
        record.components.push_back({"PollinationTag", nlohmann::json::object()});
    if (const auto* value = reg.try_get<const C::CombustibleComponent>(entity))
        record.components.push_back({"Combustible",
                                     {{"fuel_milli", value->fuel_milli},
                                      {"moisture_milli", value->moisture_milli},
                                      {"burn_state", value->burn_state},
                                      {"burn_ticks_remaining", value->burn_ticks_remaining},
                                      {"ignition_radius", value->ignition_radius}}});
    if (const auto* value = reg.try_get<const C::MortalComponent>(entity))
        record.components.push_back({"Mortal",
                                     {{"age_ticks", value->age_ticks},
                                      {"lifespan_ticks", value->lifespan_ticks},
                                      {"dead", value->dead}}});
    if (const auto* value = reg.try_get<const C::GrazeableComponent>(entity))
        record.components.push_back(
            {"Grazeable",
             {{"biomass", value->biomass}, {"last_grazed_tick", value->last_grazed_tick}}});
    if (const auto* value = reg.try_get<const C::WaterSourceComponent>(entity))
        record.components.push_back({"WaterSource", {{"output", value->output}}});
    if (const auto* value = reg.try_get<const C::IgnitionSourceComponent>(entity))
        record.components.push_back(
            {"IgnitionSource", {{"radius", value->radius}, {"intensity", value->intensity}}});
}
} // namespace pp_detail

// Prevent old mode selectors from being interpreted as allocator cursors.
template<class T>
    requires std::is_same_v<T, bool>
void BuildPlantEntitySnapshot(const entt::registry&, T) = delete;

// Project all plant entities into a deterministic snapshot. Plants need (at minimum) PlantTag +
// growth + genome + transform; soil/health/pollination/lifecycle are optional (per-plant opt-in).
[[nodiscard]] inline ::Luminumbra::Ecs::EntityRegistrySnapshot
BuildPlantEntitySnapshot(const entt::registry& reg, std::uint64_t next_id) {
    namespace C = ::Luminumbra::Components;
    ::Luminumbra::Ecs::EntityRegistrySnapshot snap;
    snap.next_id = next_id;
    snap.persistent_identity = true;
    const auto view = reg.view<const C::PlantTag>();
    if (view.size() > kPlantRecords)
        throw std::length_error("Plant roster exceeds snapshot capacity");
    snap.entities.reserve(view.size());
    for (const auto e : view) {
        const auto* identity = reg.try_get<const C::SimulationIdentityComponent>(e);
        if (!identity ||
            !reg.all_of<C::PlantGrowthComponent, C::PlantGenomeComponent, C::TransformComponent>(e))
            throw std::invalid_argument("Incomplete plant or missing simulation identity");
        ::Luminumbra::Ecs::EntitySnapshotRecord rec;
        rec.entity_id = identity->id;
        rec.name = "plant";
        if (const auto* owner = reg.try_get<const C::PlantRegionComponent>(e)) {
            if (owner->persistent_id != rec.entity_id)
                throw std::invalid_argument("Conflicting plant identities");
            rec.components.push_back({"PlantRegion",
                                      {{"owner_x", owner->owner_x},
                                       {"owner_z", owner->owner_z},
                                       {"region_stamp", owner->region_stamp}}});
        }
        pp_detail::ProjectOptionalComponents(reg, e, rec);

        const auto& tf = reg.get<const C::TransformComponent>(e);
        rec.components.push_back(
            {"Transform", {{"x", tf.position.x}, {"y", tf.position.y}, {"z", tf.position.z}}});

        const auto& gn = reg.get<const C::PlantGenomeComponent>(e);
        rec.components.push_back({"PlantGenome", {{"genes", pp_detail::GenesToJson(gn.genes)}}});

        const auto& g = reg.get<const C::PlantGrowthComponent>(e);
        rec.components.push_back({"PlantGrowth",
                                  {{"species_id", g.species_id},
                                   {"stage", g.stage},
                                   {"quality", g.quality},
                                   {"growth_points", g.growth_points},
                                   {"stress_points", g.stress_points},
                                   {"tended", g.tended},
                                   {"planted_tick", g.planted_tick},
                                   {"last_tick", g.last_tick}}});

        if (const auto* sf = reg.try_get<const C::SoilFeederComponent>(e)) {
            rec.components.push_back(
                {"SoilFeeder", {{"uptake", sf->uptake}, {"absorbed", sf->absorbed}}});
        }
        if (const auto* h = reg.try_get<const C::PlantHealthComponent>(e)) {
            rec.components.push_back({"PlantHealth",
                                      {{"infection", h->infection},
                                       {"resistance", h->resistance},
                                       {"state", h->state},
                                       {"infected_ticks", h->infected_ticks}}});
        }
        if (const auto* pc = reg.try_get<const C::PollinationComponent>(e)) {
            rec.components.push_back(
                {"Pollination",
                 {{"pollinated", pc->pollinated},
                  {"last_pollen_tick", pc->last_pollen_tick},
                  {"crosses", pc->crosses},
                  {"next_genome", pp_detail::GenesToJson(pc->next_genome.genes)}}});
        }
        if (const auto* lc = reg.try_get<const C::CropLifecycleComponent>(e)) {
            rec.components.push_back({"CropLifecycle",
                                      {{"perennial", lc->perennial},
                                       {"ripe_ticks", lc->ripe_ticks},
                                       {"lifespan_ticks", lc->lifespan_ticks},
                                       {"generations", lc->generations},
                                       {"species_id", lc->species_id}}});
        }
        snap.entities.push_back(std::move(rec));
    }
    ::Luminumbra::Ecs::SortEntityRegistrySnapshot(snap);
    return snap;
}

// The session provides the cursor even after extinction. Standalone projections
// must supply their own allocator cursor, never derive it from surviving IDs.
inline ::Luminumbra::Ecs::EntityRegistrySnapshot
BuildPlantEntitySnapshot(const entt::registry& reg) {
    const auto* source = reg.ctx().find<PlantIdentitySource>();
    return BuildPlantEntitySnapshot(reg, source ? source->ledger->next_persistent_id() : 1);
}

inline bool BuildPlantEntitySnapshot(const entt::registry& reg,
                                     ::Luminumbra::Ecs::EntityRegistrySnapshot& out,
                                     std::string& error) {
    try {
        auto candidate = BuildPlantEntitySnapshot(reg);
        if (ValidatePlantEntitySnapshot(candidate)) {
            out = std::move(candidate);
            return true;
        }
    } catch (const std::logic_error& e) {
        error = std::string("Corrupt plant authority: ") + e.what();
        return false;
    }
    error = "Corrupt plant authority: invalid identity or component value.";
    return false;
}

inline bool ValidatePlantEntitySnapshot(const ::Luminumbra::Ecs::EntityRegistrySnapshot& snap,
                                        const ::Luminumbra::world::ActiveRegionLedger& ledger,
                                        const ::Luminumbra::world::GroundObjectStore& ground,
                                        std::string& error) {
    if (!ValidatePlantEntitySnapshot(snap)) {
        error = "Corrupt plant authority: invalid identity or component value.";
        return false;
    }
    if (snap.next_id != ledger.next_persistent_id()) {
        error = "Corrupt plant authority: allocator cursor mismatch.";
        return false;
    }
    for (const auto& entry : ground.objects()) {
        if (!::Luminumbra::simulation::IsValidSimulationId(entry.first) ||
            entry.first >= snap.next_id) {
            error = "Corrupt plant authority: unallocated ground ID.";
            return false;
        }
    }
    for (const auto& record : snap.entities) {
        if (record.entity_id >= ledger.next_persistent_id() || ground.find(record.entity_id)) {
            error = "Corrupt plant authority: duplicate or unallocated plant ID.";
            return false;
        }
        const auto* owner = pp_detail::ComponentData(record, "PlantRegion");
        const auto* growth = pp_detail::ComponentData(record, "PlantGrowth");
        if (!owner)
            continue;
        const ::Luminumbra::world::RegionKey key{owner->at("owner_x").get<std::int32_t>(),
                                                 owner->at("owner_z").get<std::int32_t>()};
        if (!ledger.records().contains(key) ||
            owner->at("region_stamp").get<std::uint64_t>() > ledger.header_tick() ||
            growth->at("last_tick").get<std::uint64_t>() > ledger.header_tick()) {
            error = "Corrupt plant authority: orphaned owner or future stamp/growth tick.";
            return false;
        }
    }
    return true;
}

namespace pp_detail {
inline void ApplyOptionalComponent(entt::registry& reg,
                                   entt::entity entity,
                                   const ::Luminumbra::Ecs::EntityComponentSnapshot& component,
                                   std::uint64_t persistent_id) {
    namespace C = ::Luminumbra::Components;
    const auto& data = component.data;
    if (component.type == "FlowingWaterSource")
        reg.emplace<C::FlowingWaterSourceComponent>(entity, data.at("flow_rate").get<float>());
    else if (component.type == "Decay")
        reg.emplace<C::DecayComponent>(entity,
                                       data.at("decay_ticks").get<std::uint32_t>(),
                                       data.at("decay_duration").get<std::uint32_t>(),
                                       data.at("nutrient_released_milli").get<std::uint16_t>(),
                                       data.at("fully_decomposed").get<std::uint8_t>());
    else if (component.type == "FieldEmitter")
        reg.emplace<C::FieldEmitterComponent>(entity,
                                              data.at("channel").get<int>(),
                                              data.at("rate_raw_per_tick").get<std::uint32_t>(),
                                              data.at("radius_cells").get<int>());
    else if (component.type == "PlantRegion")
        reg.emplace<C::PlantRegionComponent>(entity,
                                             persistent_id,
                                             data.at("owner_x").get<std::int32_t>(),
                                             data.at("owner_z").get<std::int32_t>(),
                                             data.at("region_stamp").get<std::uint64_t>());
    else if (component.type == "PollinationTag")
        reg.emplace<C::PollinationTag>(entity);
    else if (component.type == "Combustible")
        reg.emplace<C::CombustibleComponent>(entity,
                                             data.at("fuel_milli").get<std::uint16_t>(),
                                             data.at("moisture_milli").get<std::uint16_t>(),
                                             data.at("burn_state").get<std::uint8_t>(),
                                             data.at("burn_ticks_remaining").get<std::uint32_t>(),
                                             data.at("ignition_radius").get<float>());
    else if (component.type == "Mortal")
        reg.emplace<C::MortalComponent>(entity,
                                        data.at("age_ticks").get<std::uint32_t>(),
                                        data.at("lifespan_ticks").get<std::uint32_t>(),
                                        data.at("dead").get<std::uint8_t>());
    else if (component.type == "Grazeable")
        reg.emplace<C::GrazeableComponent>(entity,
                                           data.at("biomass").get<float>(),
                                           data.at("last_grazed_tick").get<std::uint32_t>());
    else if (component.type == "WaterSource")
        reg.emplace<C::WaterSourceComponent>(entity, data.at("output").get<std::uint16_t>());
    else if (component.type == "IgnitionSource")
        reg.emplace<C::IgnitionSourceComponent>(
            entity, data.at("radius").get<float>(), data.at("intensity").get<float>());
}
} // namespace pp_detail

// Replace the entire plant roster, including when the saved roster is empty.
// Check capacity and surviving owners before releasing any live plants.
inline bool ApplyPlantEntitySnapshot(entt::registry& reg,
                                     const ::Luminumbra::Ecs::EntityRegistrySnapshot& snap) {
    if (!ValidatePlantEntitySnapshot(snap))
        return false;
    namespace C = ::Luminumbra::Components;
    const auto plants = reg.view<C::PlantTag>();
    const auto residents = reg.storage<entt::entity>().free_list() - plants.size();
    if (snap.entities.size() > entt::entt_traits<entt::entity>::entity_mask - residents)
        return false;
    if (!snap.entities.empty()) {
        std::set<std::uint64_t> existing_ids;
        for (const auto entity :
             reg.view<const C::SimulationIdentityComponent>(entt::exclude<C::PlantTag>))
            existing_ids.insert(reg.get<const C::SimulationIdentityComponent>(entity).id);
        for (const auto& record : snap.entities) {
            if (existing_ids.contains(record.entity_id))
                return false;
        }
    }
    std::vector<entt::entity> stale(plants.begin(), plants.end());
    if (auto* source = reg.ctx().find<PlantIdentitySource>()) {
        const auto cursor = std::max(snap.next_id, source->ledger->next_persistent_id());
        if (!source->ledger->reserve_persistent_ids(cursor))
            return false;
    }
    reg.destroy(stale.begin(), stale.end());
    for (const auto& rec : snap.entities) {
        const auto e = reg.create();
        // The session's PlantTag listener must see the saved ID before it can issue a new one.
        reg.emplace<C::SimulationIdentityComponent>(e, rec.entity_id);
        reg.emplace<C::PlantTag>(e);
        for (const auto& comp : rec.components) {
            const nlohmann::json& d = comp.data;
            pp_detail::ApplyOptionalComponent(reg, e, comp, rec.entity_id);
            if (comp.type == "Transform") {
                auto& tf = reg.emplace<C::TransformComponent>(e);
                tf.position = ::Luminumbra::Vec3(
                    d.at("x").get<float>(), d.at("y").get<float>(), d.at("z").get<float>());
            } else if (comp.type == "PlantGenome") {
                auto& gn = reg.emplace<C::PlantGenomeComponent>(e);
                pp_detail::GenesFromJson(d.at("genes"), gn.genes);
            } else if (comp.type == "PlantGrowth") {
                auto& g = reg.emplace<C::PlantGrowthComponent>(e);
                g.species_id = d.at("species_id").get<std::uint16_t>();
                g.stage = d.at("stage").get<std::uint8_t>();
                g.quality = d.at("quality").get<std::uint8_t>();
                g.growth_points = d.at("growth_points").get<std::uint32_t>();
                g.stress_points = d.at("stress_points").get<std::uint32_t>();
                g.tended = d.at("tended").get<std::uint8_t>();
                g.planted_tick = d.at("planted_tick").get<std::uint64_t>();
                g.last_tick = d.at("last_tick").get<std::uint64_t>();
            } else if (comp.type == "SoilFeeder") {
                auto& sf = reg.emplace<C::SoilFeederComponent>(e);
                sf.uptake = d.at("uptake").get<std::uint16_t>();
                sf.absorbed = d.at("absorbed").get<std::uint32_t>();
            } else if (comp.type == "PlantHealth") {
                auto& h = reg.emplace<C::PlantHealthComponent>(e);
                h.infection = d.at("infection").get<std::uint16_t>();
                h.resistance = d.at("resistance").get<std::uint16_t>();
                h.state = d.at("state").get<std::uint8_t>();
                h.infected_ticks = d.at("infected_ticks").get<std::uint32_t>();
            } else if (comp.type == "Pollination") {
                auto& pc = reg.emplace<C::PollinationComponent>(e);
                pc.pollinated = d.at("pollinated").get<bool>();
                pc.last_pollen_tick = d.at("last_pollen_tick").get<std::uint64_t>();
                pc.crosses = d.at("crosses").get<std::uint32_t>();
                pp_detail::GenesFromJson(d.at("next_genome"), pc.next_genome.genes);
            } else if (comp.type == "CropLifecycle") {
                auto& lc = reg.emplace<C::CropLifecycleComponent>(e);
                lc.perennial = d.at("perennial").get<bool>();
                lc.ripe_ticks = d.at("ripe_ticks").get<std::uint32_t>();
                lc.lifespan_ticks = d.at("lifespan_ticks").get<std::uint32_t>();
                lc.generations = d.at("generations").get<std::uint16_t>();
                lc.species_id = d.at("species_id").get<std::uint16_t>();
            }
        }
    }
    return true;
}

} // namespace luminumbra::foliage
