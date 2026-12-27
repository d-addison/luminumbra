#include "PlaceSettings.h"

#include <algorithm>
#include <limits>

#include "nlohmann/json.hpp"

namespace luminumbra::world::places {
namespace {

using Json = nlohmann::json;
using Errors = std::vector<std::string>;

constexpr std::int64_t kMaxCoordMm = 100'000'000; // 100 km from the origin
constexpr std::size_t kMaxSites = 256;

bool ParseBlock(const Json& block, PlaceSettings& out, Errors& errors) {
    const auto before = errors.size();
    if (!block.is_object()) {
        errors.emplace_back("places: must be an object");
        return false;
    }
    for (const auto& [key, value] : block.items()) {
        static_cast<void>(value);
        if (key != "sites")
            errors.push_back("places: unknown key '" + key + "'");
    }
    const auto sites = block.find("sites");
    if (sites == block.end()) {
        errors.emplace_back("places: sites is required");
        return false;
    }
    if (!sites->is_array()) {
        errors.emplace_back("places.sites: must be an array");
        return false;
    }
    if (sites->size() > kMaxSites) {
        errors.push_back("places.sites: more than " + std::to_string(kMaxSites) + " sites");
        return false;
    }
    int index = 0;
    for (const auto& item : *sites) {
        const std::string where = "places.sites[" + std::to_string(index++) + "]";
        if (!item.is_object()) {
            errors.push_back(where + ": must be an object");
            continue;
        }
        SiteSetting setting;
        for (const auto& [key, value] : item.items()) {
            if (key == "place" && value.is_string()) {
                setting.place = value.get<std::string>();
            } else if ((key == "x_mm" || key == "z_mm" || key == "quarter_turns") &&
                       value.is_number_integer()) {
                // A number above INT64_MAX would wrap to a small negative one: it is out of range.
                const bool wide =
                    value.is_number_unsigned() &&
                    value.get<std::uint64_t>() >
                        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
                const std::int64_t v =
                    wide ? std::numeric_limits<std::int64_t>::max() : value.get<std::int64_t>();
                if (key == "quarter_turns") {
                    if (wide || v < 0 || v > 3)
                        errors.push_back(where + ": quarter_turns must be 0..3");
                    setting.site.quarter_turns = static_cast<int>(v);
                } else if (wide || v < -kMaxCoordMm || v > kMaxCoordMm) {
                    errors.push_back(where + ": " + key + " is out of range");
                } else {
                    (key == "x_mm" ? setting.site.x_mm : setting.site.z_mm) = v;
                }
            } else {
                errors.push_back(where + ": unknown or mistyped key '" + key + "'");
            }
        }
        if (setting.place.empty())
            errors.push_back(where + ": place is required");
        // The same place twice at one spot would give both arrangements the same ids and
        // positions; the ledger would then drop the second one without a word.
        const bool repeated =
            std::any_of(out.sites.begin(), out.sites.end(), [&](const SiteSetting& other) {
                return other.place == setting.place && other.site.x_mm == setting.site.x_mm &&
                       other.site.z_mm == setting.site.z_mm;
            });
        if (repeated)
            errors.push_back(where + ": place '" + setting.place + "' already stands at this spot");
        out.sites.push_back(std::move(setting));
    }
    return errors.size() == before;
}

} // namespace

bool ParsePlaceSettings(std::string_view text, PlaceSettings& out, Errors& errors) {
    if (text.empty())
        return true;
    const Json block = Json::parse(text.begin(), text.end(), nullptr, false);
    if (block.is_discarded()) {
        errors.emplace_back("places: not valid JSON");
        return false;
    }
    return ParseBlock(block, out, errors);
}

bool ParsePlaceSettingsFromPreset(std::string_view text, PlaceSettings& out, Errors& errors) {
    const Json preset = Json::parse(text.begin(), text.end(), nullptr, false);
    if (preset.is_discarded() || !preset.is_object()) {
        errors.emplace_back("preset: not a JSON object");
        return false;
    }
    const auto params = preset.find("generation_params");
    if (params == preset.end() || !params->is_object())
        return true;
    const auto block = params->find("places");
    return block == params->end() ? true : ParseBlock(*block, out, errors);
}

bool CheckSites(const PlaceSettings& settings, const Catalogue& catalogue, Errors& errors) {
    const auto before = errors.size();
    for (const auto& site : settings.sites) {
        if (!catalogue.FindPlace(site.place))
            errors.push_back("places: no place named '" + site.place + "'");
    }
    return errors.size() == before;
}

std::vector<Arrangement> ArrangeAll(const Catalogue& catalogue,
                                    const PlaceSettings& settings,
                                    std::uint64_t world_seed,
                                    const GroundQuery& ground,
                                    const std::set<std::uint64_t>& taken) {
    std::vector<Arrangement> out;
    for (const auto& site : settings.sites) {
        if (const Place* place = catalogue.FindPlace(site.place))
            out.push_back(Arrange(catalogue, *place, world_seed, site.site, ground, taken));
    }
    return out;
}

} // namespace luminumbra::world::places
