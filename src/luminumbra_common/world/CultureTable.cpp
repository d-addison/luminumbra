#include "BiomeTable.h"

#include "../authoring/KitJson.h"
#include "../core/FilesystemPath.h"
#include "StructurePlacement.h"

#include <stdexcept>
#include <utility>

namespace Luminumbra::World {
namespace {
using Authoring::KitJson::Fields;
using Authoring::KitJson::FieldsOptional;
using Authoring::KitJson::Id;
using Authoring::KitJson::Json;
using Authoring::KitJson::Names;
using Authoring::KitJson::Parse;
using Authoring::KitJson::Require;

struct Inventory {
    std::string kit_id;
    Names parts;
};

Inventory ReadParts(const Json& manifest) {
    const bool v2 = manifest.at("schema") == "luminumbra.asset_kit.v2";
    Require(v2 || manifest.at("schema") == "luminumbra.asset_kit.v1",
            "unsupported culture kit schema");
    Inventory result;
    result.kit_id = Id(manifest, "kit_id");
    const auto& parts = manifest.at("parts");
    Require(parts.is_array() && !parts.empty(), "missing kit parts");
    Names seen;
    for (const auto& part : parts) {
        const auto name = Id(part, "id");
        Require(seen.insert(name).second, "duplicate kit part " + name);
        const auto kind = Id(part, "kind");
        const bool placed = v2 && kind == "prop" && part.at("prop").is_object() &&
                            part.value("detail_role", "placed") == "placed";
        if (kind == "scatter" || placed) {
            result.parts.insert(name);
        }
    }
    return result;
}

Names ReadItems(const Json& catalogue) {
    Require(catalogue.at("schema") == "luminumbra.game.items.v1" &&
                catalogue.at("items").is_array() && catalogue.at("items").size() <= 4096,
            "invalid culture item catalogue");
    Names items;
    for (const auto& item : catalogue.at("items")) {
        const auto id = item.at("id").get<std::string>();
        Require(!id.empty() && id.size() <= 64 && id.front() != '-' && id.back() != '-' &&
                    id.find("--") == std::string::npos &&
                    id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") ==
                        std::string::npos &&
                    items.insert(id).second,
                "invalid or duplicate item " + id);
    }
    return items;
}

Names Allowed(const Json& names, const Names& known, const std::string& kind) {
    Require(names.is_array(), "expected array of " + kind);
    Names result;
    for (const auto& value : names) {
        const auto name = value.get<std::string>();
        Require(!name.empty() && known.contains(name), "unknown " + kind + " " + name);
        Require(result.insert(name).second, "duplicate " + kind + " " + name);
    }
    return result;
}
} // namespace

struct BiomeTable::Cultures {
    std::map<std::string, CultureKit> kits;
    std::map<std::string, std::string> bindings;
};

void BiomeTable::BindCultures(const std::string& path,
                              std::span<const StructureTemplatePool> pools,
                              const WorldgenFileReader& read_relative) try {
    Require(ok() && !empty(), "cultures require a biome table");
    std::size_t remaining = 8 * 1024 * 1024;
    const auto read = [&](const std::string& file) {
        std::string bytes;
        Require(!file.empty() && file.find('\0') == std::string::npos &&
                    read_relative(Filesystem::PathFromUtf8(file), bytes),
                "cannot read culture dependency " + file);
        Require(bytes.size() <= remaining, "culture dependencies exceed 8 MiB");
        remaining -= bytes.size();
        return Parse(bytes);
    };
    const auto document = read(path);
    Fields(document, {"schema", "cultures", "bindings"});
    Require(document.at("schema") == "luminumbra.culture_table.v1",
            "unsupported culture table schema");
    const auto& cultures = document.at("cultures");
    const auto& bindings = document.at("bindings");
    Require(cultures.is_array() && !cultures.empty() && cultures.size() <= kNoBiome &&
                bindings.is_array() && !bindings.empty() && bindings.size() <= size(),
            "invalid culture table size");

    Names biomes;
    for (const auto& biome : m_biomes) {
        Require(biomes.insert(biome.name).second, "ambiguous biome name " + biome.name);
    }
    std::map<std::string, Names> pieces;
    for (const auto& pool : pools) {
        auto& names = pieces[pool.type];
        for (const auto& piece : pool.pieces) {
            Require(names.insert(piece.name).second, "ambiguous structure piece " + piece.name);
        }
    }
    auto result = std::make_shared<Cultures>();
    std::map<std::string, Inventory> inventories;
    Names items;
    for (const auto& row : cultures) {
        FieldsOptional(row, {"key", "structures", "props", "items"}, {"kit"});
        const auto key = Id(row, "key");
        auto [entry, inserted] = result->kits.try_emplace(key);
        Require(inserted, "duplicate culture " + key);
        auto& kit = entry->second;
        kit.key = key;
        const auto& structures = row.at("structures");
        Require(structures.is_object(), "expected structure types for " + key);
        for (const auto& [type, list] : structures.items()) {
            Require(pieces.contains(type), "unknown structure type " + type);
            kit.structures.emplace(type, Allowed(list, pieces.at(type), "structure piece"));
        }
        Require(row.at("props").is_array(), "expected prop parts for " + key);
        if (row.contains("kit")) {
            const auto file = row.at("kit").get<std::string>();
            auto [inventory, fresh] = inventories.try_emplace(file);
            if (fresh) {
                inventory->second = ReadParts(read(file));
            }
            kit.kit_id = inventory->second.kit_id;
            kit.props = Allowed(row.at("props"), inventory->second.parts, "kit part");
        } else {
            Require(row.at("props").empty(), "missing kit for " + key);
        }
        if (!row.at("items").empty() && items.empty()) {
            items = ReadItems(read("common/items/items.json"));
        }
        kit.items = Allowed(row.at("items"), items, "item");
    }
    for (const auto& row : bindings) {
        Fields(row, {"biome", "culture"});
        const auto name = row.at("biome").get<std::string>();
        const auto key = Id(row, "culture");
        Require(!name.empty() && biomes.contains(name), "unknown biome " + name);
        Require(result->kits.contains(key), "unknown culture " + key);
        Require(result->bindings.emplace(name, key).second, "duplicate biome binding " + name);
    }
    m_cultures = std::move(result);
    m_content_hash = compute_content_hash();
} catch (const Json::exception& error) {
    throw std::invalid_argument(std::string("invalid culture JSON: ") + error.what());
}

bool BiomeTable::knows_culture(const std::string& key) const {
    return m_cultures && m_cultures->kits.contains(key);
}

const CultureKit* BiomeTable::culture_for(u8 biome_id) const {
    if (!m_cultures || biome_id == kNoBiome || m_id_to_index[biome_id] == kNoBiome) {
        return nullptr;
    }
    const auto found = m_cultures->bindings.find(name_for(biome_id));
    return found == m_cultures->bindings.end() ? nullptr : &m_cultures->kits.at(found->second);
}

} // namespace Luminumbra::World
