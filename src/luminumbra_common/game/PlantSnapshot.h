#pragma once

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
#include "../core/JsonCompare.h"
#include "../core/WaterComponents.h"
#include "../ecs/EntitySnapshot.h"
#include "../simulation/SimulationIdentity.h"
#include "../world/GroundObjectStore.h"

#include "persistence/SavedJsonAdmission.h"

#include <locale>
#include <stdexcept>

namespace luminumbra::foliage {
inline constexpr std::size_t kPlantKinds = 17;
inline constexpr std::size_t kPlantRecords = 1u << 20;
// The v2 wire key remains "authority_revision". Bump only for changes to the
// plant envelope layout or semantics, independently of simulation rules.
inline constexpr std::uint32_t kPlantEnvelopeRevision = 24;

namespace pp_detail {
// Test representation before get<T>: JSON numeric conversion otherwise silently
// narrows integers and can invoke undefined behaviour for a large floating value.
template<typename T>
inline bool FitsNumber(const nlohmann::json& value) {
    if constexpr (std::is_floating_point_v<T>) {
        if (!value.is_number())
            return false;
        const double number = value.get<double>();
        return std::isfinite(number) && number >= -std::numeric_limits<T>::max() &&
               number <= std::numeric_limits<T>::max();
    } else {
        if (value.is_number_unsigned())
            return value.get<std::uint64_t>() <= std::numeric_limits<T>::max();
        if (!value.is_number_integer())
            return false;
        const auto number = value.get<std::int64_t>();
        return number >= 0 && static_cast<std::uint64_t>(number) <= std::numeric_limits<T>::max();
    }
}

inline bool ValidGenes(const nlohmann::json& genes) {
    if (!genes.is_array() || genes.size() != ::Luminumbra::Components::kPlantGeneCount)
        return false;
    for (std::size_t i = 0; i < genes.size() && i < ::Luminumbra::Components::kPlantGeneCount;
         ++i) {
        if (!FitsNumber<float>(genes[i]) || genes[i].get<double>() < 0.0 ||
            genes[i].get<double>() > 1.0)
            return false;
    }
    return true;
}

inline bool ValidComponent(const ::Luminumbra::Ecs::EntityComponentSnapshot& component) {
    namespace C = ::Luminumbra::Components;
    const auto& data = component.data;
    const auto& type = component.type;
    if (type == "Transform")
        return FitsNumber<float>(data.at("x")) && FitsNumber<float>(data.at("y")) &&
               FitsNumber<float>(data.at("z"));
    if (type == "PlantGenome")
        return ValidGenes(data.at("genes"));
    if (type == "PlantGrowth")
        return FitsNumber<std::uint16_t>(data.at("species_id")) &&
               FitsNumber<std::uint8_t>(data.at("stage")) &&
               data.at("stage").get<std::uint8_t>() < C::kPlantStageCount &&
               FitsNumber<std::uint8_t>(data.at("quality")) &&
               data.at("quality").get<std::uint8_t>() <= 100 &&
               FitsNumber<std::uint32_t>(data.at("growth_points")) &&
               FitsNumber<std::uint32_t>(data.at("stress_points")) &&
               FitsNumber<std::uint8_t>(data.at("tended")) &&
               FitsNumber<std::uint64_t>(data.at("planted_tick")) &&
               FitsNumber<std::uint64_t>(data.at("last_tick"));
    if (type == "SoilFeeder")
        return FitsNumber<std::uint16_t>(data.at("uptake")) &&
               FitsNumber<std::uint32_t>(data.at("absorbed"));
    if (type == "PlantHealth")
        return FitsNumber<std::uint16_t>(data.at("infection")) &&
               data.at("infection").get<std::uint16_t>() <= C::kDiseaseUnitScale &&
               FitsNumber<std::uint16_t>(data.at("resistance")) &&
               data.at("resistance").get<std::uint16_t>() <= C::kDiseaseUnitScale &&
               FitsNumber<std::uint8_t>(data.at("state")) &&
               data.at("state").get<std::uint8_t>() < C::kPlantDiseaseStateCount &&
               FitsNumber<std::uint32_t>(data.at("infected_ticks"));
    if (type == "Pollination")
        return data.at("pollinated").is_boolean() &&
               FitsNumber<std::uint64_t>(data.at("last_pollen_tick")) &&
               FitsNumber<std::uint32_t>(data.at("crosses")) && ValidGenes(data.at("next_genome"));
    if (type == "CropLifecycle")
        return data.at("perennial").is_boolean() &&
               FitsNumber<std::uint32_t>(data.at("ripe_ticks")) &&
               FitsNumber<std::uint32_t>(data.at("lifespan_ticks")) &&
               FitsNumber<std::uint16_t>(data.at("generations")) &&
               FitsNumber<std::uint16_t>(data.at("species_id"));
    return false;
}

inline bool ExactFloat(const nlohmann::json& value) {
    return value.is_number_float() && FitsNumber<float>(value) &&
           static_cast<double>(value.get<float>()) == value.get<double>();
}

inline bool ScalarInRange(const nlohmann::json& value, float maximum) {
    return ExactFloat(value) && value.get<double>() >= 0 && value.get<double>() <= maximum;
}

inline bool ValidOwnerCoordinate(const nlohmann::json& value) {
    if (value.is_number_unsigned())
        return value.get<std::uint64_t>() < 32768;
    return value.is_number_integer() && value.get<std::int64_t>() >= -32768 &&
           value.get<std::int64_t>() < 32768;
}

inline bool ValidPlantComponent(const ::Luminumbra::Ecs::EntityComponentSnapshot& component) {
    namespace C = ::Luminumbra::Components;
    const auto& data = component.data;
    const auto& type = component.type;
    constexpr std::array<std::pair<std::string_view, std::size_t>, kPlantKinds> fields = {
        {{"Transform", 3},
         {"PlantGenome", 1},
         {"PlantGrowth", 8},
         {"SoilFeeder", 2},
         {"PlantHealth", 4},
         {"Pollination", 4},
         {"CropLifecycle", 5},
         {"PlantRegion", 3},
         {"PollinationTag", 0},
         {"Combustible", 5},
         {"Mortal", 3},
         {"Grazeable", 2},
         {"WaterSource", 1},
         {"IgnitionSource", 2},
         {"FlowingWaterSource", 1},
         {"Decay", 4},
         {"FieldEmitter", 3}}};
    const auto found = std::find_if(
        fields.begin(), fields.end(), [&](const auto& entry) { return entry.first == type; });
    if (found == fields.end() || !data.is_object() || data.size() != found->second)
        return false;
    using Clock = ::Luminumbra::world::WorldClock;
    if (type == "Transform")
        return ExactFloat(data.at("x")) && ExactFloat(data.at("y")) && ExactFloat(data.at("z")) &&
               ::Luminumbra::world::ActiveRegionLedger::valid_anchor({data.at("x").get<float>(),
                                                                      data.at("y").get<float>(),
                                                                      data.at("z").get<float>()});
    if (type == "PlantGrowth")
        return ValidComponent(component) && data.at("planted_tick") <= data.at("last_tick") &&
               data.at("last_tick") < Clock::kTickLimit;
    if (type == "FlowingWaterSource")
        return ScalarInRange(data.at("flow_rate"), std::numeric_limits<float>::max());
    if (type == "Decay")
        return FitsNumber<std::uint32_t>(data.at("decay_ticks")) &&
               FitsNumber<std::uint32_t>(data.at("decay_duration")) &&
               data.at("decay_ticks") <= data.at("decay_duration") &&
               FitsNumber<std::uint16_t>(data.at("nutrient_released_milli")) &&
               data.at("nutrient_released_milli") <= 1000u &&
               FitsNumber<std::uint8_t>(data.at("fully_decomposed")) &&
               (data.at("fully_decomposed") == 0u ||
                (data.at("fully_decomposed") == 1u &&
                 data.at("decay_ticks") == data.at("decay_duration")));
    if (type == "FieldEmitter")
        return FitsNumber<int>(data.at("channel")) && data.at("channel") < 64u &&
               FitsNumber<std::uint32_t>(data.at("rate_raw_per_tick")) &&
               FitsNumber<int>(data.at("radius_cells")) && data.at("radius_cells") <= 31u;
    if (type == "PlantRegion")
        return ValidOwnerCoordinate(data.at("owner_x")) &&
               ValidOwnerCoordinate(data.at("owner_z")) &&
               FitsNumber<std::uint64_t>(data.at("region_stamp")) &&
               data.at("region_stamp") < Clock::kTickLimit;
    if (type == "PollinationTag")
        return data.is_object() && data.empty();
    if (type == "Combustible")
        return FitsNumber<std::uint16_t>(data.at("fuel_milli")) &&
               data.at("fuel_milli").get<std::uint16_t>() <= 1000 &&
               FitsNumber<std::uint16_t>(data.at("moisture_milli")) &&
               data.at("moisture_milli").get<std::uint16_t>() <= 1000 &&
               FitsNumber<std::uint8_t>(data.at("burn_state")) &&
               data.at("burn_state").get<std::uint8_t>() <
                   static_cast<std::uint8_t>(C::BurnState::Count) &&
               FitsNumber<std::uint32_t>(data.at("burn_ticks_remaining")) &&
               ScalarInRange(data.at("ignition_radius"), 16777216.0f);
    if (type == "Mortal")
        return FitsNumber<std::uint32_t>(data.at("age_ticks")) &&
               FitsNumber<std::uint32_t>(data.at("lifespan_ticks")) &&
               FitsNumber<std::uint8_t>(data.at("dead")) && data.at("dead").get<unsigned>() <= 1;
    if (type == "Grazeable")
        return ScalarInRange(data.at("biomass"), 1.0f) &&
               FitsNumber<std::uint32_t>(data.at("last_grazed_tick"));
    if (type == "WaterSource")
        return FitsNumber<std::uint16_t>(data.at("output"));
    if (type == "IgnitionSource")
        return ScalarInRange(data.at("radius"), 16777216.0f) &&
               ScalarInRange(data.at("intensity"), 1.0f);
    if (type == "PlantGenome" || type == "Pollination") {
        const auto& genes = data.at(type == "PlantGenome" ? "genes" : "next_genome");
        return ValidComponent(component) &&
               (type != "Pollination" || data.at("last_pollen_tick") < Clock::kTickLimit) &&
               genes.size() == C::kPlantGeneCount &&
               std::all_of(
                   genes.begin(), genes.end(), [](const auto& gene) { return ExactFloat(gene); });
    }
    return ValidComponent(component);
}

inline const nlohmann::json* ComponentData(const ::Luminumbra::Ecs::EntitySnapshotRecord& record,
                                           std::string_view type) {
    const auto found = std::find_if(record.components.begin(),
                                    record.components.end(),
                                    [&](const auto& c) { return c.type == type; });
    return found == record.components.end() ? nullptr : &found->data;
}

// Called only after the fixed core and owner payloads have passed component admission.
inline bool OwnerMatchesTransform(const ::Luminumbra::Ecs::EntitySnapshotRecord& record) {
    using Ledger = ::Luminumbra::world::ActiveRegionLedger;
    const auto* transform = ComponentData(record, "Transform");
    const auto* owner = ComponentData(record, "PlantRegion");
    const auto* growth = ComponentData(record, "PlantGrowth");
    if (!transform || !owner || !growth)
        return false;
    const ::Luminumbra::Vec3 position{transform->at("x").get<float>(),
                                      transform->at("y").get<float>(),
                                      transform->at("z").get<float>()};
    const ::Luminumbra::world::RegionKey key{owner->at("owner_x").get<std::int32_t>(),
                                             owner->at("owner_z").get<std::int32_t>()};
    const auto stamp = owner->at("region_stamp").get<std::uint64_t>();
    return Ledger::valid_anchor(position) && Ledger::region_at(position) == key &&
           stamp <= growth->at("last_tick").get<std::uint64_t>() &&
           growth->at("planted_tick").get<std::uint64_t>() <= stamp;
}

} // namespace pp_detail

inline bool ValidPlantRecord(const ::Luminumbra::Ecs::EntitySnapshotRecord& record) {
    if (record.name != "plant" ||
        !::Luminumbra::simulation::IsValidSimulationId(record.entity_id) ||
        record.components.size() > kPlantKinds)
        return false;
    std::set<std::string_view> seen;
    for (const auto& component : record.components)
        if (!seen.insert(component.type).second || !pp_detail::ValidPlantComponent(component))
            return false;
    return seen.contains("Transform") && seen.contains("PlantGenome") &&
           seen.contains("PlantGrowth") &&
           (!seen.contains("PlantRegion") || pp_detail::OwnerMatchesTransform(record));
}

inline bool ValidatePlantEntitySnapshot(const ::Luminumbra::Ecs::EntityRegistrySnapshot& snap) {
    if (snap.entities.size() > kPlantRecords || snap.next_id == 0 ||
        snap.next_id > ::Luminumbra::world::ActiveRegionLedger::kPersistentIdLimit)
        return false;
    try {
        std::set<std::uint64_t> ids;
        for (const auto& record : snap.entities)
            if (record.entity_id >= snap.next_id || !ids.insert(record.entity_id).second ||
                !ValidPlantRecord(record))
                return false;
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

namespace plant_codec_detail {
using Json = nlohmann::json;
namespace E = ::Luminumbra::Ecs;
namespace P = ::Luminumbra::Persistence;
namespace Limits = P::SavedInputLimits;
inline constexpr auto kRevision = kPlantEnvelopeRevision;
inline constexpr std::string_view kSchema = "luminumbra.plants.v2";
inline constexpr std::string_view kOrder = "simulation_id_ascending_component_type_ascending";

inline void Require(bool condition) {
    if (!condition)
        throw std::invalid_argument("invalid v2 plant record, count or component");
}

inline std::uint64_t Unsigned(const Json& number) {
    Require(number.is_number_unsigned());
    return number.get<std::uint64_t>();
}

inline E::EntitySnapshotRecord ReadRecord(Json& entity) {
    Require(entity.size() == 2 && entity.at("components").is_array());
    E::EntitySnapshotRecord record;
    record.entity_id = Unsigned(entity.at("id"));
    record.name = "plant";
    for (auto& component : entity.at("components")) {
        Require(component.is_object() && component.size() == 3 &&
                Unsigned(component.at("version")) == 1);
        const auto& type = component.at("type").get_ref<const std::string&>();
        Require(record.components.empty() || record.components.back().type < type);
        auto& data = component.at("data");
        // Negative JSON integers (including -0) are only meaningful for coordinates.
        for (auto it = data.cbegin(); it != data.cend(); ++it)
            if (it->is_number_integer() && !it->is_number_unsigned())
                Require(type == "PlantRegion" && (it.key() == "owner_x" || it.key() == "owner_z"));
        record.components.push_back({type, std::move(data)});
    }
    Require(ValidPlantRecord(record));
    return record;
}

// At most one entity is materialized at a time. The first pass verifies the
// complete document before the second allocates storage for the admitted count.
struct DocumentReader {
    E::EntityRegistrySnapshot* output;
    std::size_t records = 0;
    std::size_t components = 0;
    std::uint64_t previous = 0;
    std::array<std::set<std::string>, 8> keys{};
    std::array<std::size_t, 8> elements{};

    bool Visit(int level, Json::parse_event_t event, Json& value) {
        using Event = Json::parse_event_t;
        const auto depth = static_cast<std::size_t>(level);
        Require(depth < keys.size());
        if (event == Event::key) {
            auto& names = keys.at(depth);
            Require(names.size() < 8 && names.insert(value.get<std::string>()).second);
        } else if (event == Event::object_start) {
            Require(depth == 0 || depth == 2 || depth == 4 || depth == 5);
            keys.at(depth + 1).clear();
            if (depth == 2)
                Require(records < kPlantRecords);
            if (depth == 4)
                Require(++elements[depth] <= kPlantKinds);
        } else if (event == Event::array_start) {
            Require(depth == 1 || depth == 3 || depth == 6);
            elements[depth + 1] = 0;
        } else if (event == Event::value) {
            Require(depth == 1 || depth == 3 || depth == 5 || depth == 6 ||
                    (depth == 7 && ++elements[depth] <= 8));
        } else if (event == Event::object_end && depth == 2) {
            auto record = ReadRecord(value);
            Require(record.entity_id > previous);
            previous = record.entity_id;
            ++records;
            components += record.components.size();
            if (output)
                output->entities.push_back(std::move(record));
            return false;
        }
        return true;
    }

    std::uint64_t Read(std::string_view bytes) {
        const auto header =
            Json::parse(bytes, [this](int depth, Json::parse_event_t event, Json& value) {
                return Visit(depth, event, value);
            });
        if (header.value("schema", "") != kSchema) {
            throw std::invalid_argument("unsupported plant format (expected luminumbra.plants.v2)");
        }
        const auto revision = header.find("authority_revision");
        if (revision == header.end() || !revision->is_number_unsigned() ||
            revision->get<std::uint64_t>() != kRevision) {
            throw std::invalid_argument("unsupported plant envelope revision (expected " +
                                        std::to_string(kRevision) + ")");
        }
        Require(header.size() == 7 &&
                ::Luminumbra::Core::JsonEquals(header.at("order_contract"), kOrder) &&
                header.at("entities").is_array() && header.at("entities").empty() &&
                Unsigned(header.at("entity_count")) == records &&
                Unsigned(header.at("component_count")) == components);
        const auto next = Unsigned(header.at("next_id"));
        Require(previous < next &&
                next <= ::Luminumbra::world::ActiveRegionLedger::kPersistentIdLimit);
        return next;
    }
};
} // namespace plant_codec_detail

inline bool DecodePlantSnapshot(std::string_view bytes,
                                ::Luminumbra::Ecs::EntityRegistrySnapshot& snapshot,
                                std::string& error) try {
    using namespace plant_codec_detail;
    // No v2 key or string exceeds 64 decoded bytes. Bound the lexer's
    // scratch for a single hostile token (including six-byte JSON escapes).
    Require(P::AdmitPlantComponentBytes(bytes));
    std::size_t run = 0;
    bool quoted = false;
    bool escaped = false;
    for (const char ch : bytes) {
        if (quoted) {
            Require(++run <= 385);
            if (escaped)
                escaped = false;
            else if (ch == '\\')
                escaped = true;
            else if (ch == '"')
                quoted = false;
        } else if (ch == '"') {
            quoted = true;
            run = 0;
        } else if (ch == ',' || ch == ':' || ch == '{' || ch == '}' || ch == '[' || ch == ']' ||
                   ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t')
            run = 0;
        else
            Require(++run <= 384);
    }
    DocumentReader admission{nullptr};
    E::EntityRegistrySnapshot candidate;
    candidate.next_id = admission.Read(bytes);
    candidate.persistent_identity = true;
    candidate.entities.reserve(admission.records);
    DocumentReader{&candidate}.Read(bytes);
    snapshot = std::move(candidate);
    return true;
} catch (const std::exception& failure) {
    error = std::string(
                "Corrupt plant authority: unsupported or invalid luminumbra.plants.v2 snapshot: ") +
            failure.what();
    return false;
}

inline bool EncodePlantSnapshot(const ::Luminumbra::Ecs::EntityRegistrySnapshot& snapshot,
                                std::string& bytes,
                                std::string& error) try {
    using namespace plant_codec_detail;
    Require(ValidatePlantEntitySnapshot(snapshot));
    std::vector<const E::EntitySnapshotRecord*> ordered;
    ordered.reserve(snapshot.entities.size());
    std::size_t count = 0;
    for (const auto& record : snapshot.entities) {
        ordered.push_back(&record);
        count += record.components.size();
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
        return a->entity_id < b->entity_id;
    });
    P::LimitedJsonBuffer buffer(Limits::kPlantFileBytes);
    std::ostream stream(&buffer);
    stream.imbue(std::locale::classic());
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    stream << R"({"authority_revision":)" << kRevision << R"(,"component_count":)" << count
           << R"(,"entities":[)";
    std::size_t total = 0;
    for (const auto* record : ordered) {
        if (record != ordered.front())
            stream << ',';
        stream << R"({"components":[)";
        std::array<const E::EntityComponentSnapshot*, kPlantKinds> components{};
        std::size_t component_count = 0;
        for (const auto& component : record->components) {
            Require(component_count < components.size());
            components[component_count++] = &component;
        }
        // Small fixed-array insertion sort avoids GCC 16 std::sort heap-fallback array-bounds false
        // positives.
        for (std::size_t i = 1; i < component_count; ++i) {
            const auto* value = components[i];
            std::size_t j = i;
            while (j > 0 && value->type < components[j - 1]->type) {
                components[j] = components[j - 1];
                --j;
            }
            components[j] = value;
        }
        for (std::size_t i = 0; i < component_count; ++i) {
            const auto& component = *components[i];
            std::string encoded;
            Require(P::BoundedJsonDump(component.data, Limits::kPlantComponentBytes, encoded) &&
                    encoded.size() <= Limits::kPlantComponentAggregateBytes - total);
            total += encoded.size();
            if (i != 0)
                stream << ',';
            // Component names come exclusively from the validated fixed inventory.
            stream << R"({"data":)" << encoded << R"(,"type":")" << component.type
                   << R"(","version":1})";
        }
        stream << R"(],"id":)" << record->entity_id << '}';
    }
    stream << R"(],"entity_count":)" << ordered.size() << R"(,"next_id":)" << snapshot.next_id
           << R"(,"order_contract":")" << kOrder << R"(","schema":")" << kSchema << R"("})";
    bytes = buffer.take_bytes();
    return true;
} catch (const std::exception& failure) {
    error = std::string("Corrupt plant authority: ") + failure.what();
    return false;
}
} // namespace luminumbra::foliage
