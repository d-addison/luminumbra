#include "VariationSet.h"

#include "../core/JsonCompare.h"
#include "KitJson.h"

#include <limits>

namespace Luminumbra::Authoring {
using namespace KitJson;
namespace {
std::array<double, 2> VariationRange(const Json& row, const char* key, double lo, double hi) {
    const auto& range = row.at(key);
    Require(range.is_array() && range.size() == 2, std::string(key) + " needs 2 numbers");
    const auto low = Number(range.front(), lo, hi, key);
    const auto high = Number(range.back(), lo, hi, key);
    Require(low <= high, std::string(key) + " is reversed");
    return {low, high};
}

VariationSet LoadVariation(const std::function<bool(const std::string&)>& hasPart,
                           const Json& row) {
    VariationSet set;
    const auto& pool = row.at("pool");
    Require(pool.is_array() && !pool.empty(), "expected variation pool");
    Names seen;
    for (const auto& entry : pool) {
        Fields(entry, {"part", "weight"});
        Require(entry.at("part").is_string(), "invalid part");
        const auto part = Id(entry, "part");
        Require(hasPart(part), "unknown variation part " + part);
        Require(seen.insert(part).second, "duplicate variation part " + part);
        const auto weight =
            Number(entry.at("weight"), 0, std::numeric_limits<double>::max(), "variation weight");
        set.totalWeight += weight;
        Require(std::isfinite(set.totalWeight), "variation weight overflow");
        set.pool.push_back({part, weight, set.totalWeight});
    }
    Require(set.totalWeight > 0, "zero variation weight total");
    for (auto& member : set.pool) {
        member.upperBound /= set.totalWeight;
    }

    const auto& tint = row.at("tint_ramp");
    Require(tint.is_array() && tint.size() == 2, "tint_ramp needs 2 colors");
    set.tintRamp = {Vec3(tint.front(), 0, 1, "tint_ramp"), Vec3(tint.back(), 0, 1, "tint_ramp")};
    set.wearRange = VariationRange(row, "wear_range", 0, 1);
    set.scaleRange = VariationRange(row, "scale_range", 0.01, 10);
    const auto& season = row.at("season_ramp");
    Require(season.is_array() && season.size() == set.seasonRamp.size(),
            "season_ramp needs 4 numbers");
    for (std::size_t i = 0; i < set.seasonRamp.size(); ++i) {
        set.seasonRamp[i] = Number(season.at(i), 0, 1, "season_ramp");
    }
    return set;
}

} // namespace

VariationSets LoadVariationSets(std::string_view sidecar,
                                std::string_view kitId,
                                const std::function<bool(const std::string&)>& hasPart) try {
    const auto data = Parse(sidecar);
    Fields(data, {"schema", "kit_id", "sets", "bindings"});
    Require(data.at("schema") == "luminumbra.variation_set.v1", "unsupported variation schema");
    Require(Core::JsonEquals(data.at("kit_id"), kitId), "variation kit_id mismatch");
    const auto& rows = data.at("sets");
    Require(rows.is_array() && !rows.empty(), "expected variation sets");
    VariationSets candidate;
    candidate.kitId = kitId;
    for (const auto& row : rows) {
        Fields(row, {"id", "pool", "tint_ramp", "wear_range", "scale_range", "season_ramp"});
        Require(row.at("id").is_string(), "invalid id");
        const auto id = Id(row, "id");
        Require(!candidate.sets.contains(id), "duplicate variation set " + id);
        candidate.sets.emplace(id,
                               std::make_shared<const VariationSet>(LoadVariation(hasPart, row)));
    }

    const auto& bindings = data.at("bindings");
    FieldsOptional(bindings, {}, {"cover", "canopy", "vignette_slots", "loot", "soundscape"});
    const auto bind = [&](const char* group, VariationPools& output) {
        if (!bindings.contains(group)) {
            return;
        }
        const auto& refs = bindings.at(group);
        Require(refs.is_object(), "expected variation bindings");
        for (const auto& [key, ref] : refs.items()) {
            Require(Identifier(key), "invalid variation binding");
            Require(ref.is_string() && Identifier(ref.get_ref<const std::string&>()),
                    "invalid variation set reference");
            const auto& id = ref.get_ref<const std::string&>();
            const auto found = candidate.sets.find(id);
            Require(found != candidate.sets.end(), "unknown variation set " + id);
            output.emplace(key, found->second);
        }
    };
    bind("cover", candidate.cover);
    bind("canopy", candidate.canopy);
    bind("vignette_slots", candidate.vignetteSlots);
    bind("loot", candidate.loot);
    bind("soundscape", candidate.soundscape);
    return candidate;
} catch (const Json::exception&) {
    // Includes invalid tokens such as NaN and numbers outside binary64.
    throw std::invalid_argument("invalid variation JSON");
}

} // namespace Luminumbra::Authoring
