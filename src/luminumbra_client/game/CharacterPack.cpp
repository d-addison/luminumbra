#include "game/CharacterPack.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <utility>

namespace Luminumbra::Client {
namespace {

using Json = nlohmann::json;

bool ValidId(std::string_view id) {
    return !id.empty() && id.size() <= 32 && std::ranges::all_of(id, [](char c) {
        return std::islower(static_cast<unsigned char>(c)) ||
               std::isdigit(static_cast<unsigned char>(c)) || c == '_';
    });
}

// A file inside the pack: relative, forward slashes, nothing that climbs out.
bool InsidePack(const std::string& path) {
    if (path.empty() || path.size() > 200 || path.front() == '/' ||
        path.find('\0') != std::string::npos ||
        path.find('\\') != std::string::npos || path.find(':') != std::string::npos)
        return false;
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find('/', start);
        const auto part = path.substr(start, end == std::string::npos ? end : end - start);
        if (part.empty() || part == "." || part == "..")
            return false;
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return true;
}

bool ReadPath(const Json& entry,
              const char* key,
              const std::string& where,
              std::string& out,
              std::vector<std::string>& errors) {
    if (!entry.contains(key))
        return true;
    const auto& value = entry.at(key);
    if (!value.is_string() || !InsidePack(value.get<std::string>())) {
        errors.push_back(where + "." + key + " must be a file inside the pack");
        return false;
    }
    out = value.get<std::string>();
    return true;
}

// The authored speed of each locomotion clip: a positive finite number of metres per second.
void ReadClipSpeeds(const Json& value, CharacterClipSpeeds& out, std::vector<std::string>& errors) {
    if (!value.is_object()) {
        errors.push_back("clip_speeds_m_s must name the speed of each locomotion clip");
        return;
    }
    for (const auto& [name, speed] : value.items()) {
        float* slot = name == "walk"          ? &out.walk
                      : name == "jog"         ? &out.jog
                      : name == "run"         ? &out.run
                      : name == "crouch_walk" ? &out.crouch_walk
                      : name == "crawl"       ? &out.crawl
                                              : nullptr;
        if (!slot) {
            errors.push_back("unknown clip speed " + name);
            continue;
        }
        const double metres = speed.is_number() ? speed.get<double>() : 0.0;
        if (!speed.is_number() || !std::isfinite(metres) || metres <= 0.0 ||
            metres > static_cast<double>(kMaxClipSpeed))
            errors.push_back("clip_speeds_m_s." + name + " must be a speed above 0 and at most " +
                             std::to_string(static_cast<int>(kMaxClipSpeed)) + " m/s");
        else
            *slot = static_cast<float>(metres);
    }
}

void ReadHeadHidden(const Json& entry,
                    const std::string& where,
                    std::vector<IndexRange>& out,
                    std::vector<std::string>& errors) {
    if (!entry.contains("head_hidden"))
        return;
    const auto& list = entry.at("head_hidden");
    const std::string name = where + ".head_hidden";
    if (!list.is_array() || list.empty() || list.size() > kMaxDetailLevels) {
        errors.push_back(name + " must list one range for each of up to " +
                         std::to_string(kMaxDetailLevels) + " detail levels");
        return;
    }
    std::vector<IndexRange> ranges;
    for (const auto& item : list) {
        const bool shaped = item.is_object() && item.size() == 2 && item.contains("first") &&
                            item.contains("count") && item["first"].is_number_unsigned() &&
                            item["count"].is_number_unsigned();
        const std::uint64_t first = shaped ? item["first"].get<std::uint64_t>() : 0;
        const std::uint64_t count = shaped ? item["count"].get<std::uint64_t>() : 0;
        if (!shaped || first % 3 || count % 3 || first + count > 0x7fffffffULL) {
            errors.push_back(name + " takes {first, count} in whole triangles");
            return;
        }
        ranges.push_back({static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(count)});
    }
    out = std::move(ranges);
}

} // namespace

const CharacterRoleFiles* CharacterPack::Resolve(CharacterRole role) const {
    for (const auto candidate : FallbackRoles(role))
        if (!Entry(candidate).kit.empty())
            return &Entry(candidate);
    return nullptr;
}

bool ParseCharacterPack(std::string_view text,
                        CharacterPack& pack,
                        std::vector<std::string>& errors) {
    Json root = Json::parse(text.begin(), text.end(), nullptr, false);
    if (!root.is_object() || root.value("schema", "") != kCharacterPackSchema) {
        errors.push_back(std::string("a character pack needs the schema ") + kCharacterPackSchema);
        return false;
    }
    const std::size_t before = errors.size();
    CharacterPack parsed;
    for (const auto& [key, value] : root.items()) {
        if (key != "schema" && key != "race" && key != "roles" && key != "scale" &&
            key != "clip_speeds_m_s" && key != "action_style")
            errors.push_back("unknown field " + key);
    }
    if (!root.contains("race") || !root["race"].is_string() ||
        !ValidId(root["race"].get<std::string>()))
        errors.push_back("race must be a lower case id");
    else
        parsed.race = root["race"].get<std::string>();
    if (root.contains("scale")) {
        const auto& scale = root["scale"];
        if (!scale.is_number() ||
            scale.get<double>() < luminumbra::animation::kMinActionModelScale ||
            scale.get<double>() > luminumbra::animation::kMaxActionModelScale)
            errors.push_back("scale must be between 0.1 and 10");
        else
            parsed.scale = scale.get<float>();
    }
    if (root.contains("action_style")) {
        if (root.at("action_style") == "animated") {
            parsed.action_style = luminumbra::animation::ActionStyle::Animated;
        } else if (root.at("action_style") != "realistic") {
            errors.emplace_back("action_style must be realistic or animated");
        }
    }
    if (root.contains("clip_speeds_m_s"))
        ReadClipSpeeds(root["clip_speeds_m_s"], parsed.clip_speeds, errors);
    if (!root.contains("roles") || !root["roles"].is_object()) {
        errors.push_back("roles must list player, visitor or villager");
    } else {
        for (const auto& [name, entry] : root["roles"].items()) {
            int role = -1;
            for (int candidate = 0; candidate < static_cast<int>(CharacterRole::Count); ++candidate)
                if (RoleName(static_cast<CharacterRole>(candidate)) == name)
                    role = candidate;
            if (role < 0 || !entry.is_object()) {
                errors.push_back("unknown role " + name);
                continue;
            }
            auto& files = parsed.roles[static_cast<std::size_t>(role)];
            const std::string where = "roles." + name;
            for (const auto& [field, ignored] : entry.items()) {
                if (field != "kit" && field != "albedo" && field != "normal" && field != "orm" &&
                    field != "head_hidden" && field != "hand" && field != "actions")
                    errors.push_back("unknown field " + where + "." + field);
            }
            ReadPath(entry, "kit", where, files.kit, errors);
            ReadPath(entry, "albedo", where, files.albedo, errors);
            ReadPath(entry, "normal", where, files.normal, errors);
            ReadPath(entry, "orm", where, files.orm, errors);
            if (entry.contains("actions")) {
                const auto& pin = entry.at("actions");
                if (!pin.is_object() || pin.size() != 2 || !pin.contains("file") ||
                    !pin.contains("sha256") || !pin.at("sha256").is_string()) {
                    errors.push_back(where + ".actions needs file and sha256");
                } else {
                    ReadPath(pin, "file", where + ".actions", files.actions, errors);
                    files.actions_sha256 = pin.at("sha256").get<std::string>();
                    if (files.actions_sha256.size() != 64 ||
                        files.actions_sha256.find_first_not_of("0123456789abcdef") !=
                            std::string::npos) {
                        errors.push_back(where + ".actions needs a lowercase sha256");
                    }
                }
            }
            if (files.albedo.empty() && !(files.normal.empty() && files.orm.empty()))
                errors.push_back(where + " names a normal or orm map but no albedo");
            ReadHeadHidden(entry, where, files.head_hidden, errors);
            if (entry.contains("hand")) {
                const auto& hand = entry.at("hand");
                if (!hand.is_string() || !ValidId(hand.get<std::string>()))
                    errors.push_back(where + ".hand must be the id of a socket");
                else
                    files.hand = hand.get<std::string>();
            }
            if (files.kit.empty())
                errors.push_back(where + ".kit is missing");
        }
        if (!parsed.Resolve(CharacterRole::Villager))
            errors.push_back("a pack needs at least one role with a kit");
    }
    if (errors.size() != before)
        return false;
    pack = std::move(parsed);
    return true;
}

} // namespace Luminumbra::Client
