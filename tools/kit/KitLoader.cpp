#include "KitLoader.h"
#include "luminumbra_client/app/WorldContentKit.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string_view>

namespace Luminumbra::Kit {
namespace {
bool Lower(char c) {
    return c >= 'a' && c <= 'z';
}

bool Plain(char c) {
    return Lower(c) || (c >= '0' && c <= '9');
}

bool Identifier(std::string_view s) {
    return !s.empty() && s.size() <= 64 && Lower(s.front()) &&
           std::all_of(s.begin(), s.end(), [](char c) { return Plain(c) || c == '_'; });
}

bool GlbPath(std::string_view path) {
    if (path.size() > 255 || !path.ends_with(".glb"))
        return false;
    for (int i = 0; i < 8; ++i) {
        const auto slash = path.find('/');
        if (slash == std::string_view::npos)
            return Identifier(path.substr(0, path.size() - 4));
        const auto dir = path.substr(0, slash);
        if (dir.empty() || dir.size() > 64 || !Plain(dir.front()) ||
            !std::all_of(dir.begin(), dir.end(), [](char c) {
                return Plain(c) || c == '.' || c == '_' || c == '-';
            }))
            return false;
        path.remove_prefix(slash + 1);
    }
    return false;
}

void Fields(const Json& object,
            std::initializer_list<const char*> keys,
            const char* rule = "kit.fields",
            std::initializer_list<const char*> optional = {}) {
    const auto extras = std::count_if(
        optional.begin(), optional.end(), [&](const char* k) { return object.contains(k); });
    Require(object.is_object() && object.size() == keys.size() + static_cast<std::size_t>(extras) &&
                std::all_of(
                    keys.begin(), keys.end(), [&](const char* k) { return object.contains(k); }),
            rule);
}

std::string Id(const Json& value) {
    Require(value.is_string() && Identifier(value.get_ref<const std::string&>()), "kit.id");
    return value.get<std::string>();
}
void Inventory(const Json& glbs) {
    Require(glbs.is_object() && !glbs.empty(), "kit.inventory");
    for (const auto& [path, sha] : glbs.items()) {
        Require(GlbPath(path), "kit.path");
        Require(sha.is_string() && sha.get_ref<const std::string&>().size() == 64 &&
                    sha.get_ref<const std::string&>().find_first_not_of("0123456789abcdef") ==
                        std::string::npos,
                "kit.digest");
    }
}

std::uint64_t Count(const Json& value, std::uint64_t max, const char* rule, const Json& here) {
    Require(value.is_number_unsigned() && value <= max, rule, here);
    return value.get<std::uint64_t>();
}
} // namespace

Json Parse(Bytes input, const char* rule) {
    std::vector<std::set<std::string>> keys;
    Require(std::find(input.begin(), input.end(), 0) == input.end(), rule);
    try {
        return Json::parse(input.begin(),
                           input.end(),
                           [&](int depth, Json::parse_event_t event, const Json& value) {
                               Require(depth <= 32, rule);
                               if (event == Json::parse_event_t::object_start)
                                   keys.emplace_back();
                               else if (event == Json::parse_event_t::object_end)
                                   keys.pop_back();
                               else if (event == Json::parse_event_t::key)
                                   Require(keys.back().insert(value.get<std::string>()).second,
                                           rule);
                               return true;
                           });
    } catch (const Json::exception&) {
        throw Refusal{rule, Json::object()};
    }
}

Json LoadManifest(Bytes input) {
    Require(input.size() <= 1048576, "file.limit");
    auto doc = Parse(input, "json.invalid");
    if (doc.contains("schema") && doc.at("schema") == "luminumbra.asset_kit.v2") {
        try {
            Client::App::ValidateAssetKitManifest(
                {reinterpret_cast<const char*>(input.data()), input.size()});
        } catch (const std::invalid_argument& error) {
            throw Refusal{error.what(), Json::object()};
        }
        return doc;
    }
    Require(doc.is_object() && doc.contains("schema") &&
                (doc.at("schema") == "luminumbra.asset_kit.v1" ||
                 doc.at("schema") == "luminumbra.asset_kit.v2"),
            "kit.schema");
    // The SDK joins scatter IDs to species and biomes after loading this member.
    if (doc.at("schema") == "luminumbra.asset_kit.v2" && doc.contains("species_variants"))
        Fields(doc,
               {"schema",
                "kit_id",
                "material_version",
                "acoustic_version",
                "parts",
                "glbs",
                "species_variants"});
    else
        Fields(doc, {"schema", "kit_id", "material_version", "acoustic_version", "parts", "glbs"});
    Id(doc.at("kit_id"));
    for (const auto* key : {"material_version", "acoustic_version"})
        Require(doc.at(key).is_number_unsigned() && doc.at(key) == 1, "kit.version");
    Inventory(doc.at("glbs"));
    const auto& glbs = doc.at("glbs");
    auto& parts = doc.at("parts");
    Require(parts.is_array() && !parts.empty(), "kit.parts");
    std::set<std::string> sounds, ids, used;
    for (const auto& part : parts) {
        Fields(part, {"id", "kind", "sound_id", "lods"});
        auto id = Id(part.at("id"));
        const Json here{{"part", id}};
        Require(ids.insert(id).second, "kit.duplicate", here);
        Require(part.at("kind") == "surface" || part.at("kind") == "scatter", "kit.kind", here);
        Require(sounds.insert(Id(part.at("sound_id"))).second, "kit.sound", here);
        const auto& lods = part.at("lods");
        Require(lods.is_array() && !lods.empty() && lods.size() <= 4, "kit.lods", here);
        std::set<std::string> levels;
        for (const auto& lod : lods) {
            Fields(lod, {"level", "glb"});
            const Json at{{"part", id}, {"lod", levels.size()}};
            Require(lod.at("level").is_number_unsigned() && lod.at("level") == levels.size(),
                    "kit.level",
                    at);
            Require(lod.at("glb").is_string() && glbs.contains(lod.at("glb").get<std::string>()),
                    "kit.unresolved",
                    at);
            auto file = lod.at("glb").get<std::string>();
            Require(levels.insert(file).second, "kit.repeated", at);
            used.insert(file);
        }
    }
    Require(used.size() == glbs.size(), "kit.unused");
    // Part order is significant to the reviewed biome projection.
    return doc;
}

// Read the physical carrier table and the sample clock directly from the
// companion. The scene-dependent joins run against the compiled draw table.
Json LoadRig(Bytes input) try {
    Require(input.size() <= 1048576, "file.limit");
    auto doc = Parse(input, "json.invalid");
    Require(doc.is_object() && doc.contains("schema") &&
                doc.at("schema") == "luminumbra.prop_rig.v1",
            "rig.schema");
    Fields(doc,
           {"schema",
            "revision",
            "kit_id",
            "part_id",
            "glbs",
            "pieces",
            "surfaces",
            "mass_g",
            "roles",
            "proxies",
            "sockets",
            "joints",
            "couplings",
            "paths",
            "contacts",
            "clips"},
           "rig.fields",
           {"detail_role", "detail_tier"});
    Require(doc.at("revision").is_number_unsigned() && doc.at("revision") == 1, "rig.revision");
    Require(!doc.contains("detail_role") || doc.at("detail_role") == "placed" ||
                doc.at("detail_role") == "held",
            "rig.detail_role");
    Require(!doc.contains("detail_tier") || doc.at("detail_tier") == "default" ||
                doc.at("detail_tier") == "hero",
            "rig.detail_tier");
    Inventory(doc.at("glbs"));
    for (const auto& piece : doc.at("pieces")) {
        double previous = 0;
        std::size_t level = 0;
        for (const auto& lod : piece.at("lods")) {
            if (lod.contains("max_deviation_m")) {
                const auto& value = lod.at("max_deviation_m");
                const auto deviation = value.is_number() ? value.get<double>() : 0;
                Require(std::isfinite(deviation) && deviation > 0 && deviation >= previous,
                        "piece.max_deviation_m",
                        {{"piece", piece.at("id")}, {"lod", level}});
                previous = deviation;
            }
            ++level;
        }
    }
    const Json part{{"part", doc.at("part_id")}};
    const auto& roles = doc.at("roles");
    Require(roles.is_array() && !roles.empty() && roles.size() <= 8, "rig.mass", part);
    std::uint64_t total = 0;
    for (const auto& role : roles) {
        Json here = part;
        here["role"] = role.at("role_id");
        auto mass = Count(role.at("mass_g"), 1000000000, "rig.mass", here);
        Require(mass > 0, "rig.mass", here);
        total += mass;
    }
    Require(Count(doc.at("mass_g"), 1000000000, "rig.mass", part) == total, "rig.mass", part);
    std::size_t solids = 0;
    for (const auto& proxy : doc.at("proxies"))
        if (proxy.at("query") == false)
            ++solids;
    Require(solids <= 8,
            "proxy.solids",
            {{"part", doc.at("part_id")}, {"actual", solids}, {"limit", 8}});
    Require(doc.at("joints").size() == roles.size() - 1, "joint.count", part);
    for (const auto& clip : doc.at("clips")) {
        Json here = part;
        here["clip"] = clip.at("id");
        const auto& rate = clip.at("rate");
        Require(rate.is_array() && rate.size() == 2, "clip.rate", here);
        auto p = Count(rate.at(0), 1000000, "clip.rate", here);
        auto q = Count(rate.at(1), 1000000, "clip.rate", here);
        auto frames = Count(clip.at("frames"), 65536, "clip.rate", here);
        Require(p > 0 && q > 0 && p <= 48000 * q && frames >= 2 && clip.at("q").size() == frames,
                "clip.rate",
                here);
        for (const auto& marker : clip.at("markers")) {
            const auto frame = Count(marker.at("frame"), frames - 1, "marker.frame", part);
            Require(clip.at("loop") != true || frame < frames - 1, "marker.endpoint", here);
            const auto sample = Count(marker.at("sample"), INT64_MAX, "marker.frame", part);
            // f <= 65535 and q <= 10^6. No product can overflow uint64_t.
            const auto numerator = frame * 48000 * q;
            auto nearest = numerator / p;
            const auto twice = 2 * (numerator % p);
            if (twice > p || (twice == p && nearest % 2 != 0))
                ++nearest;
            Json at = here;
            at["sample"] = sample;
            Require(sample == nearest, "marker.sync", at);
        }
    }
    return doc;
} catch (const Json::exception&) {
    throw Refusal{"json.invalid", Json::object()};
}
} // namespace Luminumbra::Kit
