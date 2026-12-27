#pragma once

// Which of five life stages a plant shows: sprout, young, adult, old or dead.
//
// The choice reads only state that is already saved and replicated (growth stage, the crop and
// mortality counters, and what fire or sickness has done), so a visitor and the host always agree
// and a saved world loads into the same stage. Nothing here is written back, and the mapping adds
// no save field or rules revision.
//
// The table lives in data/common/foliage/scatter_set.json under plant_visual.life_stages. Wild
// species age slowly: they are capped at one stage (adult in the shipped data) unless the plant
// carries its own mortality counter. A wild plant therefore never turns old by itself, so existing
// worlds draw what they drew before. Fire or sickness still kill any plant.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "../components/CropLifecycleComponents.h"
#include "../components/MortalComponents.h"
#include "../components/PlantComponents.h"
#include "../world/PlantCondition.h"
#include "SpeciesId.h"

namespace luminumbra::foliage {

enum class LifeStage : std::uint8_t {
    Sprout,
    Young,
    Adult,
    Old,
    Dead
};
inline constexpr std::size_t kLifeStageCount = 5;
inline constexpr std::array<std::string_view, kLifeStageCount> kLifeStageNames{
    "sprout", "young", "adult", "old", "dead"};

[[nodiscard]] inline bool ParseLifeStageName(std::string_view name, LifeStage& out) {
    for (std::size_t i = 0; i < kLifeStageCount; ++i) {
        if (kLifeStageNames[i] == name) {
            out = static_cast<LifeStage>(i);
            return true;
        }
    }
    return false;
}

struct LifeStageRules {
    // One life stage for each simulation stage (seed ... fruiting). Never old or dead:
    // those two come from age or condition.
    std::array<LifeStage, Luminumbra::Components::kPlantStageCount> fromSimStage{LifeStage::Sprout,
                                                                                 LifeStage::Sprout,
                                                                                 LifeStage::Young,
                                                                                 LifeStage::Adult,
                                                                                 LifeStage::Adult,
                                                                                 LifeStage::Adult};
    // Species that age slowly. They stop at wildCap unless the plant has a mortality counter.
    std::set<std::uint16_t> wildSpecies;
    LifeStage wildCap = LifeStage::Adult;
    // A crop or mortal plant is old once this part of its lifespan (in thousandths) is used.
    std::uint32_t oldFromPermille = 750;
    // Seconds a change into each stage takes to play, and the distance beyond which a change
    // is not played at all.
    std::array<float, kLifeStageCount> growSeconds{4.f, 6.f, 8.f, 8.f, 5.f};
    float animateWithinMetres = 64.f;
};

namespace life_stage_detail {

inline bool Fail(std::string& err, const std::string& why) {
    err = "plant life stages: " + why;
    return false;
}

} // namespace life_stage_detail

// Refuses a missing, unknown or out-of-range field, so a corrupt table never half applies.
[[nodiscard]] inline bool
ParseLifeStageRules(const nlohmann::json& j, LifeStageRules& out, std::string& err) {
    using life_stage_detail::Fail;
    static const std::set<std::string> keys{"sim_stage",
                                            "wild_species",
                                            "wild_cap",
                                            "old_from_permille",
                                            "change_seconds",
                                            "animate_within_m"};
    if (!j.is_object())
        return Fail(err, "not an object");
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!keys.count(it.key()))
            return Fail(err, "unknown field " + it.key());
    }
    for (const auto& key : keys) {
        if (!j.contains(key))
            return Fail(err, "missing field " + key);
    }
    LifeStageRules rules;
    const auto& stages = j.at("sim_stage");
    constexpr std::array<std::string_view, Luminumbra::Components::kPlantStageCount> simNames{
        "seed", "sprout", "juvenile", "mature", "flowering", "fruiting"};
    if (!stages.is_object() || stages.size() != simNames.size())
        return Fail(err, "sim_stage needs exactly one row for each simulation stage");
    LifeStage previous = LifeStage::Sprout;
    for (std::size_t i = 0; i < simNames.size(); ++i) {
        const std::string name(simNames[i]);
        if (!stages.contains(name) || !stages.at(name).is_string())
            return Fail(err, "sim_stage lacks " + name);
        LifeStage stage{};
        if (!ParseLifeStageName(stages.at(name).get<std::string>(), stage) ||
            stage == LifeStage::Old || stage == LifeStage::Dead)
            return Fail(err, "sim_stage " + name + " must name sprout, young or adult");
        if (stage < previous)
            return Fail(err, "sim_stage must not go backwards at " + name);
        rules.fromSimStage[i] = previous = stage;
    }
    if (!j.at("wild_species").is_array())
        return Fail(err, "wild_species is not a list");
    for (const auto& name : j.at("wild_species")) {
        if (!name.is_string() || name.get<std::string>().empty())
            return Fail(err, "wild_species holds a non-name");
        if (!rules.wildSpecies.insert(SpeciesId16(name.get<std::string>())).second)
            return Fail(err, "wild_species repeats " + name.get<std::string>());
    }
    if (!j.at("wild_cap").is_string() ||
        !ParseLifeStageName(j.at("wild_cap").get<std::string>(), rules.wildCap) ||
        rules.wildCap == LifeStage::Dead)
        return Fail(err, "wild_cap must name a live stage");
    const auto& permille = j.at("old_from_permille");
    if (!permille.is_number_integer() || permille.get<std::int64_t>() < 1 ||
        permille.get<std::int64_t>() > 1000)
        return Fail(err, "old_from_permille must be 1 to 1000");
    rules.oldFromPermille = permille.get<std::uint32_t>();
    const auto& seconds = j.at("change_seconds");
    if (!seconds.is_object() || seconds.size() != kLifeStageCount)
        return Fail(err, "change_seconds needs one value for each stage");
    for (std::size_t i = 0; i < kLifeStageCount; ++i) {
        const std::string name(kLifeStageNames[i]);
        if (!seconds.contains(name) || !seconds.at(name).is_number())
            return Fail(err, "change_seconds lacks " + name);
        const auto value = seconds.at(name).get<float>();
        if (!std::isfinite(value) || value < 0.5f || value > 120.f)
            return Fail(err, "change_seconds " + name + " must be 0.5 to 120");
        rules.growSeconds[i] = value;
    }
    const auto& within = j.at("animate_within_m");
    if (!within.is_number() || !std::isfinite(within.get<float>()) || within.get<float>() <= 0.f ||
        within.get<float>() > 1000.f)
        return Fail(err, "animate_within_m must be above 0 and at most 1000");
    rules.animateWithinMetres = within.get<float>();
    out = std::move(rules);
    return true;
}

// Everything the choice reads. The pointers are null when the plant lacks the component.
struct LifeStageInputs {
    std::uint16_t species = 0;
    std::uint8_t simStage = 0;
    const Luminumbra::Components::MortalComponent* mortal = nullptr;
    const Luminumbra::Components::CropLifecycleComponent* crop = nullptr;
    Luminumbra::world::PlantCondition condition = Luminumbra::world::PlantCondition::Living;
};

[[nodiscard]] inline bool
ReachedOld(std::uint64_t used, std::uint64_t span, std::uint32_t permille) {
    // used / span >= permille / 1000 without a division.
    return span > 0 && used * 1000u >= span * permille;
}

[[nodiscard]] inline LifeStage LifeStageOf(const LifeStageRules& rules, const LifeStageInputs& in) {
    using Luminumbra::world::PlantCondition;
    if (in.condition == PlantCondition::Withered || in.condition == PlantCondition::Burnt)
        return LifeStage::Dead;
    if (in.mortal && in.mortal->dead)
        return LifeStage::Dead;
    const auto simStage = std::min<std::size_t>(in.simStage, rules.fromSimStage.size() - 1);
    const auto base = rules.fromSimStage[simStage];
    const bool slow = rules.wildSpecies.count(in.species) != 0 && !in.mortal;
    if (slow)
        return std::min(base, rules.wildCap);
    auto stage = base;
    constexpr auto fruiting =
        static_cast<std::uint8_t>(Luminumbra::Components::PlantStage::Fruiting);
    if (in.mortal && in.mortal->lifespan_ticks != 0xFFFFFFFFu &&
        ReachedOld(in.mortal->age_ticks, in.mortal->lifespan_ticks, rules.oldFromPermille))
        stage = LifeStage::Old;
    if (in.crop && in.simStage >= fruiting && in.crop->lifespan_ticks != 0xFFFFFFFFu &&
        ReachedOld(in.crop->ripe_ticks, in.crop->lifespan_ticks, rules.oldFromPermille))
        stage = LifeStage::Old;
    return stage;
}

} // namespace luminumbra::foliage
