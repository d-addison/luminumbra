#include "WorldContentKit.h"

#include "luminumbra_common/authoring/PrefabDigest.h"

#include <algorithm>
#include <initializer_list>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace Luminumbra::Client::App {
namespace {
using Json = nlohmann::json;
using Names = std::set<std::string>;
using Authoring::Detail::Sha256;

void Require(bool condition, const std::string& error) {
    if (!condition)
        throw std::invalid_argument(error);
}

Json Parse(std::string_view bytes) {
    // The parser otherwise treats an embedded zero byte as end of input.
    Require(bytes.find('\0') == std::string_view::npos, "embedded zero byte in kit JSON");
    // Reject ambiguous documents before the JSON library overwrites duplicate keys.
    std::vector<Names> objects;
    return Json::parse(bytes, [&](int depth, Json::parse_event_t event, const Json& value) {
        Require(depth <= 32, "kit JSON nesting exceeds limit");
        if (event == Json::parse_event_t::object_start)
            objects.emplace_back();
        else if (event == Json::parse_event_t::object_end)
            objects.pop_back();
        else if (event == Json::parse_event_t::key) {
            const auto& key = value.get_ref<const std::string&>();
            Require(objects.back().insert(key).second, "duplicate JSON key " + key);
        }
        return true;
    });
}

void Fields(const Json& object, std::initializer_list<const char*> keys) {
    Require(object.is_object() && object.size() == keys.size(), "unexpected kit fields");
    for (const auto* key : keys)
        Require(object.contains(key), std::string("missing field ") + key);
}

bool Identifier(std::string_view id, bool surface = false) {
    const auto lower = [](char c) {
        return c >= 'a' && c <= 'z';
    };
    const auto upper = [](char c) {
        return c >= 'A' && c <= 'Z';
    };
    return !id.empty() && id.size() <= 64 && (surface ? upper(id.front()) : lower(id.front())) &&
           std::all_of(id.begin(), id.end(), [&](char c) {
               return lower(c) || (surface && upper(c)) || (c >= '0' && c <= '9') || c == '_';
           });
}

// Producer kits key GLBs by relative path (parts/<id>/<version>/<variant>/lod<N>.glb).
// Directory segments start with a lowercase letter or digit, which rules out "." and "..";
// the file stem is an identifier. Absolute, empty and parent segments are refused.
bool GlbPath(std::string_view path) {
    constexpr std::size_t kMaxSegments = 8;
    if (path.size() > 255 || !path.ends_with(".glb"))
        return false;
    std::size_t segments = 0;
    std::size_t start = 0;
    for (;;) {
        const auto end = path.find('/', start);
        ++segments;
        if (end == std::string_view::npos) {
            const auto file = path.substr(start);
            return segments <= kMaxSegments && Identifier(file.substr(0, file.size() - 4));
        }
        const auto segment = path.substr(start, end - start);
        const auto plain = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        };
        if (segment.empty() || segment.size() > 64 || !plain(segment.front()) ||
            !std::all_of(segment.begin(), segment.end(), [&](char c) {
                return plain(c) || c == '_' || c == '.' || c == '-';
            }))
            return false;
        start = end + 1;
    }
}

std::string Id(const Json& object, const char* field) {
    auto id = object.at(field).get<std::string>();
    Require(Identifier(id), std::string("invalid ") + field);
    return id;
}

void CheckVersions(const Json& document) {
    const auto& material = document.at("material_version");
    const auto& acoustic = document.at("acoustic_version");
    Require(material.is_number_unsigned() && material == WorldContentKit::materialVersion,
            "unsupported material version");
    Require(acoustic.is_number_unsigned() && acoustic == WorldContentKit::acousticVersion,
            "unsupported acoustic version");
}

void LoadParts(WorldContentKit& kit, const Json& manifest, const KitGlbs& glbs) {
    Fields(manifest, {"schema", "kit_id", "material_version", "acoustic_version", "glbs", "parts"});
    Require(manifest.at("schema") == "luminumbra.asset_kit.v1", "unsupported kit schema");
    kit.kitId = Id(manifest, "kit_id");
    CheckVersions(manifest);

    const auto& files = manifest.at("glbs");
    Require(files.is_object() && !files.empty() && files.size() == glbs.size(),
            "GLB inventory mismatch");
    for (const auto& [name, digest] : files.items()) {
        Require(GlbPath(name), "invalid GLB name " + name);
        const auto it = glbs.find(name);
        Require(it != glbs.end() && !it->second.empty() && digest == Sha256(it->second),
                "GLB digest mismatch " + name);
    }

    const auto& parts = manifest.at("parts");
    Require(parts.is_array() && !parts.empty(), "expected kit parts");
    Names sounds, usedFiles;
    for (const auto& part : parts) {
        Fields(part, {"id", "kind", "sound_id", "lods"});
        const auto id = Id(part, "id");
        KitPart entry{Id(part, "kind"), Id(part, "sound_id"), {}};
        Require(entry.kind == "surface" || entry.kind == "scatter", "unknown part kind " + id);
        Require(sounds.insert(entry.soundId).second, "duplicate sound_id " + entry.soundId);
        const auto& lods = part.at("lods");
        Require(lods.is_array() && !lods.empty() && lods.size() <= 4, "invalid LOD count " + id);
        for (const auto& lod : lods) {
            Require(!lod.contains("sound_id"), "per-LOD sound change " + id);
            Fields(lod, {"level", "glb"});
            const auto& level = lod.at("level");
            Require(level.is_number_unsigned() && level == entry.lodGlbs.size(),
                    "non-contiguous LOD " + id);
            const auto name = lod.at("glb").get<std::string>();
            Require(files.contains(name), "unresolved GLB " + name);
            Require(std::find(entry.lodGlbs.begin(), entry.lodGlbs.end(), name) ==
                        entry.lodGlbs.end(),
                    "repeated LOD file " + id);
            entry.lodGlbs.push_back(name);
            usedFiles.insert(name);
        }
        Require(kit.parts.emplace(id, std::move(entry)).second, "duplicate part " + id);
    }
    Require(usedFiles.size() == files.size(), "unused GLB");
}

Json ResolveBiomes(WorldContentKit& kit, const Json& atlas, const Json& bindings) {
    Fields(bindings, {"schema", "kit_id", "surface", "scatter"});
    Require(bindings.at("schema") == "luminumbra.biome_content.v1", "unsupported bindings schema");
    Require(bindings.at("kit_id") == kit.kitId, "kit_id mismatch");
    Require(atlas.at("schema") == "luminumbra.biome_table.v1", "unsupported biome schema");
    const auto& rows = atlas.at("biomes");
    Require(rows.is_array() && !rows.empty(), "expected biome rows");
    Names usedParts, names, materials, scatterKeys;
    std::set<std::uint8_t> ids;
    const auto resolve = [&](const char* kind, const Json& value, Names& used) {
        const auto key = value.get<std::string>();
        const auto& table = bindings.at(kind);
        Require(Identifier(key, std::string_view(kind) == "surface") && table.contains(key),
                "unmapped biome key " + key);
        const auto id = table.at(key).get<std::string>();
        const auto part = kit.parts.find(id);
        Require(part != kit.parts.end() && part->second.kind == kind,
                "unresolved " + key + " part " + id);
        used.insert(key);
        usedParts.insert(id);
        return id;
    };

    Json projection = Json::array();
    for (const auto& row : rows) {
        const auto& id = row.at("id");
        Require(id.is_number_unsigned() && id.get<std::uint64_t>() < 255, "invalid biome id");
        BiomeContent biome{id.get<std::uint8_t>(), Id(row, "name"), {}, {}};
        Require(ids.insert(biome.id).second && names.insert(biome.name).second,
                "duplicate biome " + biome.name);
        const auto& palette = row.at("surface");
        Fields(palette, {"top", "filler", "depth", "underwater"});
        for (const auto& [slot, key] : palette.items())
            biome.surfaceParts.emplace(slot, resolve("surface", key, materials));
        const auto& scatter = row.at("vegetation").at("scatter");
        Require(scatter.is_array() && !scatter.empty(), "missing scatter " + biome.name);
        Names perBiome;
        for (const auto& key : scatter) {
            const auto part = resolve("scatter", key, scatterKeys);
            Require(perBiome.insert(key.get<std::string>()).second,
                    "duplicate scatter " + biome.name);
            biome.scatterParts.push_back(part);
        }
        projection.push_back(Json::array({id, biome.name, palette, scatter}));
        kit.biomes.push_back(std::move(biome));
    }
    Require(materials.size() == bindings.at("surface").size() &&
                scatterKeys.size() == bindings.at("scatter").size(),
            "unused biome binding");
    Require(usedParts.size() == kit.parts.size(), "unused kit part");
    return projection;
}
} // namespace

WorldContentKit LoadWorldContentKit(std::string_view atlas,
                                    std::string_view bindings,
                                    std::string_view manifest,
                                    const KitGlbs& glbs,
                                    std::string_view expectedSha256) try {
    WorldContentKit kit;
    const auto source = Parse(atlas);
    const auto mapping = Parse(bindings);
    const auto assets = Parse(manifest);
    LoadParts(kit, assets, glbs);
    const auto projection = ResolveBiomes(kit, source, mapping);
    const auto canonical = Json::array({source.at("schema"), projection, mapping, assets}).dump();
    const auto digest =
        Sha256({reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size()});
    Require(digest == expectedSha256, "world content digest mismatch " + digest);
    return kit;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

PartSounds
LoadPartSounds(const WorldContentKit& kit, std::string_view sidecar, std::string_view bank) try {
    const auto document = Parse(sidecar);
    Fields(document, {"schema", "kit_id", "material_version", "acoustic_version", "bindings"});
    Require(document.at("schema") == "luminumbra.part_sound.v1", "unsupported part sound schema");
    Require(document.at("kit_id") == kit.kitId, "sound kit_id mismatch");
    CheckVersions(document);

    const auto metadata = Parse(bank);
    const auto& events = metadata.at("events");
    Require(metadata.at("bank_id") == "sfx_main" && events.is_object(), "invalid SFX bank");
    const auto& rows = document.at("bindings");
    Require(rows.is_array(), "expected sound bindings");
    std::map<std::string, std::string> partIds;
    for (const auto& [id, part] : kit.parts)
        partIds.emplace(part.soundId, id);

    PartSounds result;
    for (const auto& row : rows) {
        Fields(row, {"sound_id", "acoustic_class", "event"});
        const auto sound = Id(row, "sound_id");
        const auto found = partIds.find(sound);
        Require(found != partIds.end(), "orphan sound_id " + sound);
        const auto& id = found->second;
        const auto& part = kit.parts.at(id);
        const auto kind = Id(row, "acoustic_class");
        const bool contact = part.kind == "surface";
        Require(kind == (contact ? "contact" : "rustle"), "invalid acoustic class " + id);
        const auto key = Id(row, "event");
        Require(events.contains(key), "orphan event " + key);
        const auto& event = events.at(key);
        Require(event.is_object() && event.value("is_3d", false) && !event.value("is_2d", false),
                "non-spatial event " + key);
        const auto& files = event.at("files");
        Require(files.is_array() && !files.empty() &&
                    std::all_of(files.begin(),
                                files.end(),
                                [](const Json& file) {
                                    return file.is_string() &&
                                           !file.get_ref<const std::string&>().empty();
                                }),
                "invalid recording metadata " + key);
        const auto cls = contact ? AcousticClass::Contact : AcousticClass::Rustle;
        Require(result.emplace(id, PartSound{sound, key, cls, part.lodGlbs.size()}).second,
                "duplicate sound binding " + sound);
    }
    for (const auto& [id, part] : kit.parts)
        Require(result.contains(id), "missing sound binding " + part.soundId);
    return result;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}
} // namespace Luminumbra::Client::App
