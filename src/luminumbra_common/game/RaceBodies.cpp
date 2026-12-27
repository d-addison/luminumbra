#include "game/RaceBodies.h"

#include "net/SessionJoinProtocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>
#include <sstream>
#include <utility>

namespace luminumbra::game {
namespace {
// Ordered, so the file's order of the races is the order of the choice and of the host's
// fallback, the same on every machine.
using Json = nlohmann::ordered_json;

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

// A list of [pitch, millimetres] pairs, level first, pitches falling.
void ParseForwardByPitch(const Json& entry,
                         const std::string& where,
                         RaceBody& race,
                         std::vector<std::string>& errors) {
    const auto found = entry.find("view_forward_by_pitch");
    if (found == entry.end())
        return;
    const std::string name = where + ".view_forward_by_pitch";
    if (!found->is_array() || found->empty() || found->size() > 8) {
        errors.push_back(name + " must list 1 to 8 [pitch, millimetres] pairs");
        return;
    }
    std::vector<RaceBody::ForwardAtPitch> list;
    for (const auto& item : *found) {
        if (!item.is_array() || item.size() != 2 || !item[0].is_number_integer() ||
            !item[1].is_number_integer() || item[0].get<std::int64_t>() < -90 ||
            item[0].get<std::int64_t>() > 0 || item[1].get<std::int64_t>() < -500 ||
            item[1].get<std::int64_t>() > 500) {
            errors.push_back(name + " pairs are a pitch from -90 to 0 and -500 to 500 mm");
            return;
        }
        list.push_back({static_cast<std::int32_t>(item[0].get<std::int64_t>()),
                        static_cast<std::int32_t>(item[1].get<std::int64_t>())});
    }
    for (std::size_t i = 1; i < list.size(); ++i)
        if (list[i].pitch_deg >= list[i - 1].pitch_deg) {
            errors.push_back(name + " pitches must fall from level to straight down");
            return;
        }
    if (list.front().pitch_deg != 0 || list.front().forward_mm != race.view_forward_mm) {
        errors.push_back(name + " must start level at view_forward_mm");
        return;
    }
    race.view_forward_by_pitch = std::move(list);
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
    static constexpr auto kKeys = std::to_array<std::string_view>({"eye_height_mm",
                                                                   "view_forward_mm",
                                                                   "stance_eye_mm",
                                                                   "stance_forward_mm",
                                                                   "wall_reach_mm",
                                                                   "view_forward_by_pitch",
                                                                   "body_height_mm",
                                                                   "stance_heights_mm",
                                                                   "stride_mm",
                                                                   "speeds_mm_s",
                                                                   "selectable",
                                                                   "note"});
    for (const auto& item : entry.items()) {
        if (std::ranges::find(kKeys, item.key()) == kKeys.end())
            errors.push_back(where + " has the unknown field " + item.key());
    }
    Number(entry, "eye_height_mm", 600, 3000, race.eye_height_mm, where, errors);
    Number(entry, "view_forward_mm", -500, 500, race.view_forward_mm, where, errors);
    List(entry, "stance_eye_mm", 100, 3000, race.stance_eye_mm, where, errors);
    List(entry, "stance_forward_mm", 1, 1000, race.stance_forward_mm, where, errors);
    List(entry, "wall_reach_mm", 200, 1500, race.wall_reach_mm, where, errors);
    ParseForwardByPitch(entry, where, race, errors);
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
    for (std::size_t i = 0; i < race.stance_eye_mm.size(); ++i)
        if (race.stance_eye_mm[i] != 0 && race.stance_eye_mm[i] > heights[i])
            errors.push_back(where + ".stance_eye_mm is above its stance capsule");
    if (race.stance_eye_mm != std::array<std::int32_t, 3>{0, 0, 0} &&
        race.stance_eye_mm[0] != race.eye_height_mm)
        errors.push_back(where + ".stance_eye_mm must start at eye_height_mm");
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
           a.stance_eye_mm == b.stance_eye_mm && a.stance_forward_mm == b.stance_forward_mm &&
           a.wall_reach_mm == b.wall_reach_mm &&
           a.view_forward_by_pitch == b.view_forward_by_pitch &&
           a.body_height_mm == b.body_height_mm;
}

std::int32_t StanceEyeMm(const RaceBody& race, std::size_t posture) {
    const auto stance = std::min(posture, race.stance_heights_mm.size() - 1);
    if (race.stance_eye_mm[stance] > 0)
        return race.stance_eye_mm[stance];
    return race.eye_height_mm - (race.stance_heights_mm[0] - race.stance_heights_mm[stance]);
}

float ViewForwardMm(const RaceBody& race, float pitch_deg, std::size_t posture) {
    const auto stance = std::min(posture, race.stance_forward_mm.size() - 1);
    const float level = race.stance_forward_mm[stance] > 0
                            ? static_cast<float>(race.stance_forward_mm[stance])
                            : static_cast<float>(race.view_forward_mm);
    const auto& list = race.view_forward_by_pitch;
    if (list.empty() || pitch_deg >= static_cast<float>(list.front().pitch_deg))
        return level;
    float curve = static_cast<float>(list.back().forward_mm);
    for (std::size_t i = 1; i < list.size(); ++i) {
        if (pitch_deg >= static_cast<float>(list[i].pitch_deg)) {
            const float span = static_cast<float>(list[i - 1].pitch_deg - list[i].pitch_deg);
            const float at = (static_cast<float>(list[i - 1].pitch_deg) - pitch_deg) / span;
            curve = static_cast<float>(list[i - 1].forward_mm) +
                    at * static_cast<float>(list[i].forward_mm - list[i - 1].forward_mm);
            break;
        }
    }
    return level + curve - static_cast<float>(list.front().forward_mm);
}

std::int32_t SettledForwardMm(const RaceBody& race, std::int32_t pitch_units, std::size_t posture) {
    const auto stance = std::min(posture, race.stance_forward_mm.size() - 1);
    const std::int64_t level =
        race.stance_forward_mm[stance] > 0 ? race.stance_forward_mm[stance] : race.view_forward_mm;
    const auto& list = race.view_forward_by_pitch;
    constexpr std::int64_t kUnitsPerDegree = 256;
    if (list.empty() || pitch_units >= list.front().pitch_deg * kUnitsPerDegree)
        return static_cast<std::int32_t>(level);
    std::int64_t curve = list.back().forward_mm;
    for (std::size_t i = 1; i < list.size(); ++i) {
        const std::int64_t below = list[i].pitch_deg * kUnitsPerDegree;
        if (pitch_units < below)
            continue;
        const std::int64_t above = list[i - 1].pitch_deg * kUnitsPerDegree;
        const std::int64_t span = above - below;
        const std::int64_t num =
            static_cast<std::int64_t>(list[i].forward_mm - list[i - 1].forward_mm) *
            (above - pitch_units);
        // Halfway rounds away from zero, on every machine alike.
        const std::int64_t step = num >= 0 ? (num + span / 2) / span : -((-num + span / 2) / span);
        curve = list[i - 1].forward_mm + step;
        break;
    }
    return static_cast<std::int32_t>(level + curve - list.front().forward_mm);
}

float ViewRayGapMm(const RaceBody& race, float pitch_deg, std::size_t posture) {
    constexpr float kRadiansPerDegree = 0.017453292519943295f;
    return std::fabs(ViewForwardMm(race, pitch_deg, posture) *
                     std::sin(pitch_deg * kRadiansPerDegree));
}

WallProbe WallProbeOf(const RaceBody& race, std::size_t posture) {
    const auto stance = std::min(posture, race.wall_reach_mm.size() - 1);
    // 1.1 m for the 1.7 m eye of the default body.
    constexpr float kChestOfEye = 1.1f / 1.7f;
    return {std::max(0.15f, static_cast<float>(StanceEyeMm(race, posture)) * 0.001f * kChestOfEye),
            static_cast<float>(race.wall_reach_mm[stance]) * 0.001f};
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

std::uint64_t RaceBodies::Digest() const {
    return DigestRows(false);
}

std::uint64_t RaceBodies::SessionDigest() const {
    return DigestRows(true);
}

std::uint64_t RaceBodies::DigestRows(bool players_only) const {
    const auto count = players_only ? std::ranges::count(m_races, true, &RaceBody::selectable)
                                    : std::ssize(m_races);
    if (count == 0)
        return 0;
    // FNV-1a over fixed-width little-endian values; text is hashed with its length.
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto byte = [&](std::uint8_t value) {
        hash = (hash ^ value) * 0x100000001b3ull;
    };
    const auto number = [&](std::int64_t value) {
        for (int shift = 0; shift < 64; shift += 8)
            byte(static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> shift));
    };
    const auto text = [&](const std::string& value) {
        number(static_cast<std::int64_t>(value.size()));
        for (const char c : value)
            byte(static_cast<std::uint8_t>(c));
    };
    number(static_cast<std::int64_t>(count));
    for (const auto& race : m_races) {
        if (players_only && !race.selectable)
            continue;
        text(race.id);
        number(race.eye_height_mm);
        number(race.view_forward_mm);
        for (const auto value : race.stance_eye_mm)
            number(value);
        for (const auto value : race.stance_forward_mm)
            number(value);
        for (const auto value : race.wall_reach_mm)
            number(value);
        number(static_cast<std::int64_t>(race.view_forward_by_pitch.size()));
        for (const auto& entry : race.view_forward_by_pitch) {
            number(entry.pitch_deg);
            number(entry.forward_mm);
        }
        number(race.body_height_mm);
        for (const auto value : race.stance_heights_mm)
            number(value);
        number(race.stride_mm);
        for (const auto value : race.speeds_mm_s)
            number(value);
        byte(race.selectable ? 1 : 0);
    }
    return hash == 0 ? 1 : hash;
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
