#include "game/RaceBodies.h"

#include "net/SessionJoinProtocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <utility>

namespace luminumbra::game {
namespace {
using Json = nlohmann::json;

constexpr std::string_view kSchema = "luminumbra.race_bodies.v1";
constexpr std::size_t kMaxRaces = 16;

// The id of a race is also the character that a player names when it joins.
bool ValidId(std::string_view id) {
    return !id.empty() && Luminumbra::Net::ValidSessionCharacter(id);
}

// Reads an integer in [low, high] when the key is present.
void Number(const Json& entry,
            const char* key,
            std::int32_t low,
            std::int32_t high,
            std::int32_t& out,
            const std::string& where,
            std::vector<std::string>& errors) {
    const auto found = entry.find(key);
    if (found == entry.end())
        return;
    if (!found->is_number_integer()) {
        errors.push_back(where + "." + key + " must be a whole number");
        return;
    }
    const auto value = found->get<std::int64_t>();
    if (value < low || value > high) {
        errors.push_back(where + "." + key + " must be " + std::to_string(low) + " to " +
                         std::to_string(high));
        return;
    }
    out = static_cast<std::int32_t>(value);
}

template<std::size_t N>
void List(const Json& entry,
          const char* key,
          std::int32_t low,
          std::int32_t high,
          std::array<std::int32_t, N>& out,
          const std::string& where,
          std::vector<std::string>& errors) {
    const auto found = entry.find(key);
    if (found == entry.end())
        return;
    if (!found->is_array() || found->size() != N) {
        errors.push_back(where + "." + key + " must list " + std::to_string(N) + " numbers");
        return;
    }
    auto next = out;
    for (std::size_t i = 0; i < N; ++i) {
        const auto& item = (*found)[i];
        if (!item.is_number_integer() || item.get<std::int64_t>() < low ||
            item.get<std::int64_t>() > high) {
            errors.push_back(where + "." + key + " entries must be " + std::to_string(low) +
                             " to " + std::to_string(high));
            return;
        }
        next[i] = static_cast<std::int32_t>(item.get<std::int64_t>());
    }
    out = next;
}

void ParseRace(const std::string& id,
               const Json& entry,
               RaceBody& race,
               std::vector<std::string>& errors) {
    const std::string where = "races." + id;
    race.id = id;
    if (!entry.is_object()) {
        errors.push_back(where + " must be an object");
        return;
    }
    static constexpr std::array<std::string_view, 8> kKeys{"eye_height_mm",
                                                           "view_forward_mm",
                                                           "body_height_mm",
                                                           "stance_heights_mm",
                                                           "stride_mm",
                                                           "speeds_mm_s",
                                                           "selectable",
                                                           "note"};
    for (const auto& item : entry.items()) {
        if (std::ranges::find(kKeys, item.key()) == kKeys.end())
            errors.push_back(where + " has the unknown field " + item.key());
    }
    Number(entry, "eye_height_mm", 600, 3000, race.eye_height_mm, where, errors);
    Number(entry, "view_forward_mm", -500, 500, race.view_forward_mm, where, errors);
    Number(entry, "body_height_mm", 600, 3000, race.body_height_mm, where, errors);
    // 300 mm is the least a capsule of the generated rig's radius can have.
    List(entry, "stance_heights_mm", 300, 3000, race.stance_heights_mm, where, errors);
    Number(entry, "stride_mm", 500, 10000, race.stride_mm, where, errors);
    List(entry, "speeds_mm_s", 100, 12000, race.speeds_mm_s, where, errors);
    if (const auto found = entry.find("selectable"); found != entry.end()) {
        if (found->is_boolean())
            race.selectable = found->get<bool>();
        else
            errors.push_back(where + ".selectable must be true or false");
    }
    const auto& heights = race.stance_heights_mm;
    if (!(heights[0] > heights[1] && heights[1] > heights[2]))
        errors.push_back(where + ".stance_heights_mm must fall from standing to prone");
    if (race.eye_height_mm > heights[0])
        errors.push_back(where + ".eye_height_mm is above the standing capsule");
    if (race.speeds_mm_s[0] > race.speeds_mm_s[1])
        errors.push_back(where + ".speeds_mm_s walks faster than it sprints");
}
} // namespace

const RaceBody& DefaultRaceBody() {
    static const RaceBody kDefault;
    return kDefault;
}

bool SameBuild(const RaceBody& a, const RaceBody& b) {
    return a.stance_heights_mm == b.stance_heights_mm && a.stride_mm == b.stride_mm &&
           a.speeds_mm_s == b.speeds_mm_s;
}

bool SameView(const RaceBody& a, const RaceBody& b) {
    return a.eye_height_mm == b.eye_height_mm && a.view_forward_mm == b.view_forward_mm &&
           a.body_height_mm == b.body_height_mm;
}

bool RaceBodies::Parse(std::string_view text, std::vector<std::string>& errors) {
    const auto first = errors.size();
    Json doc = Json::parse(text.begin(), text.end(), nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        errors.push_back("races.json is not a JSON object");
        return false;
    }
    if (doc.value("schema", std::string()) != kSchema)
        errors.push_back("races.json schema must be " + std::string(kSchema));
    const auto races = doc.find("races");
    std::vector<RaceBody> parsed;
    if (races == doc.end() || !races->is_object()) {
        errors.push_back("races.json needs a races object");
    } else if (races->size() > kMaxRaces) {
        errors.push_back("races.json lists more than " + std::to_string(kMaxRaces) + " races");
    } else {
        for (const auto& item : races->items()) {
            if (!ValidId(item.key())) {
                errors.push_back("race id \"" + item.key() +
                                 "\" must be lowercase letters, digits or _");
                continue;
            }
            RaceBody race;
            ParseRace(item.key(), item.value(), race, errors);
            parsed.push_back(std::move(race));
        }
    }
    if (errors.size() != first)
        return false;
    m_races = std::move(parsed);
    return true;
}

bool RaceBodies::Read(const std::filesystem::path& root, std::vector<std::string>& errors) {
    const auto path = root / kRaceBodiesPath;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        m_races.clear();
        return true;
    }
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    if (!in) {
        errors.push_back("cannot read " + path.string());
        return false;
    }
    return Parse(text.str(), errors);
}

const RaceBody& RaceBodies::Find(std::string_view id) const {
    const auto found = std::ranges::find(m_races, id, &RaceBody::id);
    return found == m_races.end() ? DefaultRaceBody() : *found;
}

bool RaceBodies::Has(std::string_view id) const {
    return std::ranges::find(m_races, id, &RaceBody::id) != m_races.end();
}

std::vector<std::string> RaceBodies::Startable() const {
    std::vector<std::string> ids;
    for (const auto& race : m_races)
        if (race.selectable)
            ids.push_back(race.id);
    return ids;
}

std::shared_ptr<const RaceBodies> LoadRaceBodies(const std::filesystem::path& root,
                                                 std::vector<std::string>& errors) {
    auto table = std::make_shared<RaceBodies>();
    if (!table->Read(root, errors))
        table = std::make_shared<RaceBodies>();
    return table;
}

std::string RaceBodies::Admit(std::string_view requested) const {
    const auto startable = Startable();
    if (startable.empty())
        return {};
    return std::ranges::find(startable, requested) != startable.end() ? std::string(requested)
                                                                       : startable.front();
}

} // namespace luminumbra::game
