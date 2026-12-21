#include "ItemCatalogue.h"
#include "StrictItemJson.h"
#include "authoring/PrefabDigest.h"
#include "core/JsonCompare.h"

#include <algorithm>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace luminumbra::game {
namespace {
using Json = nlohmann::json;
using Luminumbra::Core::JsonEquals;
bool NameValid(std::string_view name) {
    if (name.empty() || name.size() > 64 || name.front() == '-' || name.back() == '-')
        return false;
    bool hyphen = false;
    for (const char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') || (c == '-' && hyphen))
            return false;
        hyphen = c == '-';
    }
    return true;
}
bool Lower(char c) {
    return c >= 'a' && c <= 'z';
}
bool Digit(char c) {
    return c >= '0' && c <= '9';
}
// [a-z][a-z0-9_]{0,63}, the asset kit part ID grammar.
bool PartValid(std::string_view part) {
    if (part.empty() || part.size() > 64 || !Lower(part.front()))
        return false;
    for (const char c : part)
        if (!Lower(c) && !Digit(c) && c != '_')
            return false;
    return true;
}
// [a-z][a-z0-9_-]*-v[0-9]+(\.[0-9]+)*, the versioned parts-library bundle key.
bool KitKeyValid(std::string_view key) {
    const auto split = key.rfind("-v");
    if (key.size() > 64 || split == std::string_view::npos || split == 0 || !Lower(key.front()))
        return false;
    for (const char c : key.substr(0, split))
        if (!Lower(c) && !Digit(c) && c != '_' && c != '-')
            return false;
    // Digit groups separated by single dots; a later "-v" cannot appear in this suffix.
    const auto version = key.substr(split + 2);
    bool digit = false;
    for (const char c : version) {
        if (c == '.' && digit)
            digit = false;
        else if (Digit(c))
            digit = true;
        else
            return false;
    }
    return digit;
}
bool PinValid(std::string_view pin) {
    return pin.size() == 64 && pin.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
std::string ReadBounded(const std::filesystem::path& path, std::size_t limit) {
    if (std::filesystem::is_symlink(path) || !std::filesystem::is_regular_file(path) ||
        std::filesystem::file_size(path) > limit)
        throw std::invalid_argument("missing, linked, nonregular or oversized " +
                                    path.filename().string());
    std::ifstream input(path, std::ios::binary);
    std::string bytes(limit + 1, '\0');
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(input.gcount()));
    if (input.bad() || (!input.eof() && input.fail()) || bytes.size() > limit)
        throw std::invalid_argument("unreadable " + path.filename().string());
    return bytes;
}
std::string ContainerItemId(const ItemDefinition& item) {
    // A leading digit needs a letter even at the 64-byte limit. Types are unique in
    // the catalogue, and NameValid forbids both '_' and '--', reserving '__' here.
    if (item.id.front() >= '0' && item.id.front() <= '9')
        return "item__" + std::to_string(item.type);
    auto id = item.id;
    std::replace(id.begin(), id.end(), '-', '_');
    return id;
}
std::uint32_t U32(const Json& value) {
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() > UINT32_MAX)
        throw std::invalid_argument("expected strict u32");
    return value.get<std::uint32_t>();
}
} // namespace

std::optional<KitPartReference> ParseKitPartReference(std::string_view model_id) {
    const auto split = model_id.find(':');
    if (split == std::string_view::npos)
        return std::nullopt;
    const KitPartReference reference{model_id.substr(0, split), model_id.substr(split + 1)};
    if (!KitKeyValid(reference.kit) || !PartValid(reference.part))
        return std::nullopt;
    return reference;
}

bool PinnedKitParts::Add(std::string key,
                         std::string pin,
                         const std::set<std::string>& parts,
                         std::string& error) {
    if (!KitKeyValid(key) || !PinValid(pin) || m_kits.contains(key)) {
        error = "Pinned kit parts: invalid or repeated kit key or manifest pin: " + key;
        return false;
    }
    Kit kit{std::move(pin), {}};
    for (const auto& part : parts) {
        if (!PartValid(part)) {
            error = "Pinned kit parts: invalid part id in " + key + ": " + part;
            return false;
        }
        kit.parts.insert(part);
    }
    m_kits.emplace(std::move(key), std::move(kit));
    error.clear();
    return true;
}

bool PinnedKitParts::LoadPartsLibrary(const std::filesystem::path& library,
                                      PinnedKitParts& out,
                                      std::string& error) {
    try {
        const auto pins = detail::ParseUniqueKeys(ReadBounded(library / "pins.json", kMaxBytes));
        if (!pins.is_object())
            throw std::invalid_argument("expected a pins object");
        PinnedKitParts candidate;
        for (const auto& [key, pin] : pins.items()) {
            if (!KitKeyValid(key))
                throw std::invalid_argument("invalid kit key " + key);
            const auto& identity = pin.at("members").at("manifest.json");
            const auto sha256 = identity.at("sha256").get<std::string>();
            const auto bytes = ReadBounded(library / "manifests" / (key + ".json"), kMaxBytes);
            const std::span<const std::uint8_t> view{
                reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
            if (!identity.at("size").is_number_unsigned() || identity.at("size") != bytes.size() ||
                Luminumbra::Authoring::Detail::Sha256(view) != sha256)
                throw std::invalid_argument("reviewed manifest does not match its pin: " + key);
            const auto manifest = detail::ParseUniqueKeys(bytes);
            std::set<std::string> parts;
            for (const auto& part : manifest.at("parts"))
                if (!parts.insert(part.at("id").get<std::string>()).second)
                    throw std::invalid_argument("repeated part id in " + key);
            std::string added;
            if (!candidate.Add(key, sha256, parts, added))
                throw std::invalid_argument(added);
        }
        out = std::move(candidate);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Pinned kit parts: ") + exception.what();
        return false;
    }
}

bool PinnedKitParts::LoadInstalledFractures(const std::filesystem::path& root,
                                            Luminumbra::Destruction::FractureLibrary& library,
                                            std::string& error) {
    namespace fs = std::filesystem;
    namespace Destruction = Luminumbra::Destruction;
    const auto bytes = [](const std::string& text) {
        return std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(text.data()),
                                             text.size()};
    };
    try {
        const auto index = root / "parts-library";
        const auto installed = root / "build" / "parts-library";
        const auto pins = detail::ParseUniqueKeys(ReadBounded(index / "pins.json", kMaxBytes));
        const auto bundles =
            detail::ParseUniqueKeys(ReadBounded(index / "bundles.json", kMaxBytes));
        Destruction::FractureLibrary staged;
        for (const auto& [key, pin] : pins.items()) {
            const auto& members = pin.at("members");
            const auto digest = bundles.at(key).at("sha256").get<std::string>();
            if (!KitKeyValid(key) || !PinValid(digest))
                throw std::invalid_argument("invalid kit identity");
            const auto directory = installed / key / digest;
            if (!fs::exists(directory))
                continue;
            if (fs::is_symlink(installed / key) || fs::is_symlink(directory))
                throw std::invalid_argument("linked kit directory");
            const auto read = [&](const std::string& name, std::size_t limit) {
                auto path = directory;
                if (name.empty() || name.size() > 255 || name.front() == '/' ||
                    name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-./") !=
                        std::string::npos)
                    throw std::invalid_argument("invalid kit member");
                for (const auto& part : fs::path(name)) {
                    path /= part;
                    if (part == ".." || part == "." || fs::is_symlink(path))
                        throw std::invalid_argument("invalid kit member path");
                }
                auto data = ReadBounded(path, limit);
                const auto& identity = members.at(name);
                if (identity.at("size") != data.size() ||
                    identity.at("sha256") != Luminumbra::Authoring::Detail::Sha256(bytes(data)))
                    throw std::invalid_argument("kit member pin mismatch: " + name);
                return data;
            };
            const auto manifest = detail::ParseUniqueKeys(read("manifest.json", kMaxBytes));
            for (const auto& part : manifest.at("parts")) {
                if (!part.contains("prop") || !part.at("prop").contains("fracture"))
                    continue;
                const auto glb = part.at("prop").at("fracture").get<std::string>();
                if (!glb.ends_with(".glb") || manifest.at("schema") != "luminumbra.asset_kit.v2")
                    throw std::invalid_argument("invalid fracture member");
                const auto name = glb.substr(0, glb.size() - 4) + ".fracture.json";
                if (manifest.at("fracture_sidecars").at(name) != members.at(name).at("sha256") ||
                    manifest.at("glbs").at(glb) != members.at(glb).at("sha256"))
                    throw std::invalid_argument("fracture manifest pin mismatch");
                const auto sidecar = read(name, Destruction::kMaxSidecarBytes);
                const auto mesh = read(glb, Destruction::kMaxFractureGlbBytes);
                const auto loaded = Destruction::load_fracture_set(sidecar, bytes(mesh));
                if (!loaded.ok())
                    throw std::invalid_argument("invalid fracture set: " + name);
                staged.emplace(loaded.set->digest, loaded.set);
            }
        }
        library.merge(staged);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = std::string("destruction.unregistered: ") + exception.what();
        return false;
    }
}

const std::string* PinnedKitParts::Pin(std::string_view key) const {
    const auto it = m_kits.find(key);
    return it == m_kits.end() ? nullptr : &it->second.pin;
}

bool PinnedKitParts::Contains(std::string_view key, std::string_view part) const {
    const auto it = m_kits.find(key);
    return it != m_kits.end() && it->second.parts.contains(part);
}

bool ItemCatalogue::parse(std::string_view bytes, ItemCatalogue& out, std::string& error) {
    try {
        if (bytes.empty() || bytes.size() > kMaxBytes || bytes.back() != '\n' ||
            bytes.find('\r') != std::string_view::npos || bytes.starts_with("\xef\xbb\xbf"))
            throw std::invalid_argument("expected bounded UTF-8, LF, no BOM and final LF");
        // dump() also validates UTF-8 in parsed string values.
        const auto document = detail::ParseUniqueKeys(bytes);
        (void)document.dump();
        if (!document.is_object() || document.size() != 2 ||
            !JsonEquals(document.at("schema"), kSchema) || !document.at("items").is_array() ||
            document.at("items").size() > kMaxItems)
            throw std::invalid_argument("invalid catalogue root/schema/limit");
        ItemCatalogue candidate;
        std::string previous;
        for (const auto& entry : document.at("items")) {
            if (!entry.is_object() || entry.size() != (entry.contains("render") ? 6u : 5u))
                throw std::invalid_argument("invalid item keys");
            ItemDefinition item;
            item.id = entry.at("id").get<std::string>();
            if (!NameValid(item.id) || (!previous.empty() && item.id <= previous))
                throw std::invalid_argument("invalid, duplicate or unsorted item id");
            previous = item.id;
            item.type = ItemTypeId(item.id);
            item.despawn_after = U32(entry.at("despawn_after"));
            item.payload = U32(entry.at("payload"));
            item.mass_g = U32(entry.at("mass_g"));
            item.volume_ml = U32(entry.at("volume_ml"));
            if (item.type == 0 || candidate.m_types.contains(item.type))
                throw std::invalid_argument("zero or colliding item type");
            if (entry.contains("render")) {
                const auto& render = entry.at("render");
                if (!render.is_object() || render.size() != 2)
                    throw std::invalid_argument("invalid render keys");
                ItemRender reference{render.at("model_id").get<std::string>(),
                                     U32(render.at("material_id"))};
                if (!ParseKitPartReference(reference.model_id))
                    throw std::invalid_argument(
                        "malformed render model_id, expected a kit part as <kit key>:<part id>");
                item.render = std::move(reference);
            }
            item.container_id = ContainerItemId(item);
            if (!candidate.m_containerTraits.Add(
                    item.container_id,
                    {item.mass_g, item.volume_ml, Luminumbra::Containers::kMaxStackCount, {}},
                    error))
                throw std::invalid_argument(error);
            candidate.m_types.emplace(item.type, item.id);
            candidate.m_items.emplace(item.id, std::move(item));
        }
        out = std::move(candidate);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Item catalogue: ") + exception.what();
        return false;
    }
}

bool ItemCatalogue::load(const std::filesystem::path& path,
                         ItemCatalogue& out,
                         std::string& error) {
    try {
        if (!std::filesystem::is_regular_file(path) || std::filesystem::file_size(path) > kMaxBytes)
            throw std::invalid_argument("missing, nonregular or oversized file");
        std::ifstream input(path, std::ios::binary);
        if (!input)
            throw std::invalid_argument("unreadable file");
        // Bound the captured read even if the file grows after file_size().
        std::string bytes(kMaxBytes + 1, '\0');
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(input.gcount()));
        if (input.bad() || (!input.eof() && input.fail()))
            throw std::invalid_argument("read failure");
        return parse(bytes, out, error);
    } catch (const std::exception& exception) {
        error = std::string("Item catalogue: ") + exception.what();
        return false;
    }
}

const ItemDefinition* ItemCatalogue::FindByName(std::string_view name) const {
    const auto it = m_items.find(name);
    return it == m_items.end() ? nullptr : &it->second;
}
const ItemDefinition* ItemCatalogue::FindByType(std::uint32_t type) const {
    const auto it = m_types.find(type);
    return it == m_types.end() ? nullptr : FindByName(it->second);
}
std::vector<const ItemDefinition*> ItemCatalogue::FindByModel(std::string_view model_id) const {
    std::vector<const ItemDefinition*> items;
    for (const auto& [name, item] : m_items)
        if (item.render && item.render->model_id == model_id)
            items.push_back(&item);
    return items;
}
bool ItemCatalogue::ValidateGameAdmission(std::string& error) const {
    return ValidateGameAdmission(PinnedKitParts{}, error);
}
bool ItemCatalogue::ValidateGameAdmission(const PinnedKitParts& pinned, std::string& error) const {
    const auto* seed = FindByName("farming-seed");
    if (!seed || seed->payload != 0) {
        error = "Item catalogue requires farming-seed with payload zero.";
        return false;
    }
    for (const auto& [name, item] : m_items) {
        if (!item.render)
            continue;
        const auto& model = item.render->model_id;
        const auto reference = ParseKitPartReference(model);
        if (!reference) {
            error = "Item catalogue render reference is malformed: " + name + " names " + model;
            return false;
        }
        if (!pinned.Pin(reference->kit)) {
            error = "Item catalogue render reference names an unpinned kit: " + name + " names " +
                    model;
            return false;
        }
        if (!pinned.Contains(reference->kit, reference->part)) {
            error =
                "Item catalogue render reference names an unknown part of a pinned kit: " + name +
                " names " + model;
            return false;
        }
    }
    error.clear();
    return true;
}
} // namespace luminumbra::game
