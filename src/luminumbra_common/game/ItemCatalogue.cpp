#include "ItemCatalogue.h"
#include "CookingTable.h"
#include "ItemContainers.h"
#include "MakingTable.h"
#include "StrictItemJson.h"
#include "authoring/PrefabDigest.h"
#include "core/JsonCompare.h"

#include <algorithm>
#include <array>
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
std::uint64_t Fold(std::uint64_t digest, std::string_view bytes) {
    for (const char byte : bytes)
        digest = (digest ^ static_cast<unsigned char>(byte)) * 1099511628211ull;
    return digest;
}
std::uint32_t U32(const Json& value) {
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() > UINT32_MAX)
        throw std::invalid_argument("expected strict u32");
    return value.get<std::uint32_t>();
}

using Luminumbra::Containers::ItemStateKind;

std::uint32_t Positive(const Json& entry, const char* key, std::uint32_t limit) {
    if (!entry.contains(key) || !entry.at(key).is_number_unsigned() ||
        entry.at(key).get<std::uint64_t>() == 0 || entry.at(key).get<std::uint64_t>() > limit) {
        throw std::invalid_argument(std::string(key) + " must be an integer in 1.." +
                                    std::to_string(limit));
    }
    return entry.at(key).get<std::uint32_t>();
}

std::string Name(const Json& entry, const char* key) {
    if (!entry.contains(key) || !entry.at(key).is_string() ||
        !NameValid(entry.at(key).get_ref<const std::string&>())) {
        throw std::invalid_argument(std::string(key) + " requires a valid name");
    }
    return entry.at(key).get<std::string>();
}

FoodState ParseFoodState(std::string_view value) {
    if (value == "raw") {
        return FoodState::Raw;
    }
    if (value == "cooked") {
        return FoodState::Cooked;
    }
    if (value == "dried") {
        return FoodState::Dried;
    }
    if (value == "burnt") {
        return FoodState::Burnt;
    }
    if (value == "spoiled") {
        return FoodState::Spoiled;
    }
    throw std::invalid_argument("food_state must be raw, cooked, dried, burnt or spoiled");
}

CellRules ParseCellRules(const Json& rules) {
    if (!rules.is_object() || rules.size() != 4) {
        throw std::invalid_argument("cell rules need exactly capacity, progress_per_unit, "
                                    "crank_cooldown_ticks and crank_units");
    }
    // The saved charge and progress are 16-bit fields.
    CellRules out{Positive(rules, "capacity", 65535),
                  Positive(rules, "progress_per_unit", 65535),
                  Positive(rules, "crank_cooldown_ticks", 1u << 30),
                  Positive(rules, "crank_units", 65535)};
    if (out.crank_units > out.capacity) {
        throw std::invalid_argument("crank_units exceeds the capacity");
    }
    return out;
}

SocketRules ParseSocketRules(const Json& rules) {
    if (!rules.is_object() || rules.size() != 3) {
        throw std::invalid_argument("socket needs exactly hand_speed_milli, "
                                    "powered_speed_milli and charge_per_use");
    }
    return {Positive(rules, "hand_speed_milli", kMaxSpeedMilli),
            Positive(rules, "powered_speed_milli", kMaxSpeedMilli),
            Positive(rules, "charge_per_use", 65535),
            {}};
}

ItemStateKind ParseKind(const Json& entry, ItemDefinition& item) {
    const auto kind = entry.contains("kind") ? Name(entry, "kind") : "plain";
    if (kind != "tool" &&
        (entry.contains("tool_action") || entry.contains("wear_per_use") ||
         entry.contains("socket") || (kind != "cell" && entry.contains("repair_material")))) {
        throw std::invalid_argument("tool fields require kind tool");
    }
    if (kind != "cell" && entry.contains("cell")) {
        throw std::invalid_argument("cell rules require kind cell");
    }
    if (kind != "food" && (entry.contains("food_state") || entry.contains("keep_ticks") ||
                           entry.contains("spoils_into"))) {
        throw std::invalid_argument("food fields require kind food");
    }
    if (kind == "plain") {
        return ItemStateKind::None;
    }
    if (item.payload != 0) {
        throw std::invalid_argument("tools and food require zero payload for storage");
    }
    if (kind == "cell") {
        if ((entry.contains("stack") && item.stack != 1) || item.food_milli != 0 ||
            item.despawn_after != 0 || !entry.contains("cell")) {
            throw std::invalid_argument(
                "cells require stack 1, zero despawn_after, rules and no food_milli");
        }
        item.kind = ItemKind::Cell;
        item.stack = 1;
        item.cell = ParseCellRules(entry.at("cell"));
        if (entry.contains("repair_material")) {
            item.repair_material = Name(entry, "repair_material");
        }
        return ItemStateKind::Cell;
    }
    if (kind == "tool") {
        if ((entry.contains("stack") && item.stack != 1) || item.food_milli != 0) {
            throw std::invalid_argument("tools require stack 1 and cannot have food_milli");
        }
        item.kind = ItemKind::Tool;
        item.stack = 1;
        item.tool_action = Name(entry, "tool_action");
        item.wear_per_use = static_cast<std::uint8_t>(Positive(entry, "wear_per_use", 100));
        if (entry.contains("repair_material")) {
            item.repair_material = Name(entry, "repair_material");
        }
        if (entry.contains("socket")) {
            if (item.despawn_after != 0) {
                throw std::invalid_argument("socketed tools require zero despawn_after");
            }
            item.socket = ParseSocketRules(entry.at("socket"));
            return ItemStateKind::SocketTool;
        }
        return ItemStateKind::Condition;
    }
    if (kind != "food") {
        throw std::invalid_argument("kind must be plain, tool, food or cell");
    }
    item.kind = ItemKind::Food;
    item.food_state = ParseFoodState(Name(entry, "food_state"));
    if (item.food_state == FoodState::Spoiled || item.food_state == FoodState::Burnt) {
        if (entry.contains("keep_ticks") || entry.contains("spoils_into")) {
            throw std::invalid_argument("burnt and spoiled food cannot spoil again");
        }
        if (item.food_state == FoodState::Spoiled && item.food_milli != 0) {
            throw std::invalid_argument("spoiled food cannot have food_milli");
        }
    } else {
        item.keep_ticks = Positive(entry, "keep_ticks", UINT32_MAX);
        if (entry.contains("spoils_into")) {
            item.spoils_into = Name(entry, "spoils_into");
        }
    }
    return ItemStateKind::Batch;
}
} // namespace

ItemState ItemDefinition::NewState(std::uint64_t tick) const {
    return {.made_tick = kind == ItemKind::Food ? tick : 0};
}

bool ItemDefinition::Spoiled(ItemState state, std::uint64_t tick) const {
    return kind == ItemKind::Food &&
           (food_state == FoodState::Spoiled ||
            (keep_ticks != 0 && tick >= state.made_tick && tick - state.made_tick >= keep_ticks));
}

std::optional<FoodStatus> ItemDefinition::FoodAt(ItemState state, std::uint64_t tick) const {
    if (kind != ItemKind::Food) {
        return std::nullopt;
    }
    if (Spoiled(state, tick)) {
        return FoodStatus{FoodState::Spoiled, spoils_into.empty() ? id : spoils_into};
    }
    return FoodStatus{food_state, id};
}

std::uint32_t WorkSpeedMilli(std::uint32_t condition) {
    return 500u + 5u * (std::min)(condition, 100u);
}

std::uint32_t WorkTicks(std::uint32_t speed_milli, std::uint32_t condition) {
    // speed <= 1e6 and wear <= 1000 keep the product below 2^30 * 2^10; the numerator is 6e6.
    const std::uint64_t divisor =
        static_cast<std::uint64_t>(speed_milli) * WorkSpeedMilli(condition);
    const std::uint64_t numerator = static_cast<std::uint64_t>(kBaseWorkTicks) * 1000u * 1000u;
    const std::uint64_t ticks = numerator / divisor + (numerator % divisor != 0 ? 1u : 0u);
    return static_cast<std::uint32_t>((std::max<std::uint64_t>)(1u, ticks));
}

WorkQuote QuoteWork(const ItemDefinition& tool, ItemState state) {
    const bool powered =
        tool.socket && state.cell.present() && state.cell.charge >= tool.socket->charge_per_use;
    const auto speed = !tool.socket ? 1000u
                       : powered    ? tool.socket->powered_speed_milli
                                    : tool.socket->hand_speed_milli;
    return {WorkTicks(speed, state.condition), powered};
}

ItemState AfterWork(const ItemDefinition& tool, ItemState state, bool powered) {
    state = AfterUse(tool, state, true);
    if (powered && tool.socket && state.cell.charge >= tool.socket->charge_per_use) {
        state.cell.charge =
            static_cast<std::uint16_t>(state.cell.charge - tool.socket->charge_per_use);
    }
    return state;
}

ItemState AfterUse(const ItemDefinition& item, ItemState state, bool succeeded) {
    if (succeeded && item.kind == ItemKind::Tool) {
        const auto wear = (std::min)(state.condition, item.wear_per_use);
        state.condition = static_cast<std::uint8_t>(state.condition - wear);
    }
    return state;
}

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
        // A socket names the one cell definition, which may sort after the tool.
        std::string cell_name;
        for (const auto& entry : document.at("items")) {
            if (entry.is_object() && entry.contains("kind") && entry.at("kind") == "cell") {
                if (!cell_name.empty() || !entry.contains("id") || !entry.at("id").is_string()) {
                    throw std::invalid_argument("exactly one cell definition is allowed");
                }
                cell_name = entry.at("id").get<std::string>();
            }
        }
        ItemDefinition cell_probe;
        cell_probe.id = cell_name;
        cell_probe.type = ItemTypeId(cell_name);
        const auto cell_container = cell_name.empty() || !NameValid(cell_name)
                                        ? std::string{}
                                        : ContainerItemId(cell_probe);
        for (const auto& entry : document.at("items")) {
            if (!entry.is_object())
                throw std::invalid_argument("invalid item keys");
            std::size_t keys = 5;
            constexpr auto optional = std::to_array<const char*>({"render",
                                                                  "sound",
                                                                  "fallback",
                                                                  "food_milli",
                                                                  "stack",
                                                                  "kind",
                                                                  "tool_action",
                                                                  "wear_per_use",
                                                                  "repair_material",
                                                                  "food_state",
                                                                  "keep_ticks",
                                                                  "spoils_into",
                                                                  "cell",
                                                                  "socket"});
            for (const auto* key : optional) {
                keys += entry.contains(key) ? 1u : 0u;
            }
            if (entry.size() != keys)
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
            if (entry.contains("sound")) {
                item.sound = entry.at("sound").get<std::string>();
                if (!PartValid(item.sound))
                    throw std::invalid_argument("invalid item sound material");
            }
            if (entry.contains("fallback")) {
                item.fallback = entry.at("fallback").get<std::string>();
                if (!PartValid(item.fallback))
                    throw std::invalid_argument("invalid item fallback look");
            }
            if (entry.contains("food_milli")) {
                item.food_milli = U32(entry.at("food_milli"));
                if (item.food_milli == 0 || item.food_milli > kMaxFoodMilli)
                    throw std::invalid_argument("item food_milli is outside 1..1000");
            }
            if (entry.contains("stack")) {
                item.stack = U32(entry.at("stack"));
                if (item.stack == 0 || item.stack > Luminumbra::Containers::kMaxStackCount)
                    throw std::invalid_argument("item stack is outside 1..1000000");
            }
            const auto state_kind = ParseKind(entry, item);
            if (item.socket && cell_container.empty()) {
                throw std::invalid_argument("a socketed tool needs a cell definition");
            }
            item.container_id = ContainerItemId(item);
            if (!candidate.m_containerTraits.Add(item.container_id,
                                                 {item.mass_g,
                                                  item.volume_ml,
                                                  item.stack,
                                                  state_kind == ItemStateKind::Cell
                                                      ? std::vector<std::string>{kCellTag}
                                                      : std::vector<std::string>{},
                                                  state_kind,
                                                  item.socket ? cell_container : std::string{}},
                                                 error)) {
                throw std::invalid_argument(error);
            }
            candidate.m_types.emplace(item.type, item.id);
            candidate.m_items.emplace(item.id, std::move(item));
        }
        // Resolve after parsing so references may point forward in the sorted catalogue.
        const ItemDefinition* cell_item = candidate.FindByName(cell_name);
        for (auto& [id, item] : candidate.m_items) {
            if (!item.repair_material.empty()) {
                // Repair uses up one plain item; an individually identified item cannot be used up.
                const auto* material = candidate.FindByName(item.repair_material);
                if (item.repair_material == id || !material || material->kind == ItemKind::Cell ||
                    material->socket) {
                    throw std::invalid_argument("invalid repair_material for " + id);
                }
            }
            if (item.socket) {
                item.socket->cell = *cell_item->cell;
                // The tool must really get faster at every wear level, after rounding.
                for (std::uint32_t condition = 0; condition <= 100; ++condition) {
                    if (item.socket->charge_per_use > item.socket->cell.capacity ||
                        WorkTicks(item.socket->powered_speed_milli, condition) >=
                            WorkTicks(item.socket->hand_speed_milli, condition)) {
                        throw std::invalid_argument("socket of " + id +
                                                    " does not shorten the work");
                    }
                }
            }
            if (!item.spoils_into.empty()) {
                const auto* target = candidate.FindByName(item.spoils_into);
                if (!target || target->kind != ItemKind::Food ||
                    target->food_state != FoodState::Spoiled) {
                    throw std::invalid_argument("spoils_into must name spoiled food for " + id);
                }
            }
        }
        candidate.m_digest = Fold(14695981039346656037ull, bytes);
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

std::shared_ptr<const ItemCatalogue> ItemCatalogue::Installed(const std::filesystem::path& root,
                                                              std::string& error) {
    error.clear();
    std::error_code missing;
    if (!std::filesystem::exists(root / kRelativePath, missing))
        return {};
    ItemCatalogue items;
    if (!load(root / kRelativePath, items, error))
        return {};
    const auto containers = root / ItemContainers::kRelativePath;
    if (std::filesystem::exists(containers, missing)) {
        try {
            if (!items.AddContainers(ReadBounded(containers, kMaxBytes), error))
                return {};
        } catch (const std::exception& exception) {
            error = std::string("Containers: ") + exception.what();
            return {};
        }
    }
    const auto cooking = root / CookingTable::kRelativePath;
    if (std::filesystem::exists(cooking, missing)) {
        try {
            if (!items.AddCooking(ReadBounded(cooking, kMaxBytes), error))
                return {};
        } catch (const std::exception& exception) {
            error = std::string("Cooking table: ") + exception.what();
            return {};
        }
    }
    const auto making = root / MakingTable::kRelativePath;
    if (std::filesystem::exists(making, missing)) {
        try {
            if (!items.AddMaking(ReadBounded(making, kMaxBytes), error))
                return {};
        } catch (const std::exception& exception) {
            error = std::string("Making table: ") + exception.what();
            return {};
        }
    }
    return std::make_shared<const ItemCatalogue>(std::move(items));
}

std::shared_ptr<const ItemCatalogue> ItemCatalogue::ForGame(const std::filesystem::path& root,
                                                            std::string& error) {
    auto items = Installed(root, error);
    if (!items) {
        if (error.empty())
            error = std::string("Missing game item catalogue: ") + kRelativePath;
        return {};
    }
    // A headless installation can omit the library only if nothing names a kit part.
    PinnedKitParts pins;
    const auto library = root / "parts-library";
    std::error_code missing;
    if (std::filesystem::status(library, missing).type() != std::filesystem::file_type::not_found &&
        !PinnedKitParts::LoadPartsLibrary(library, pins, error))
        return {};
    if (!items->ValidateGameAdmission(pins, error))
        return {};
    return items;
}

bool ItemCatalogue::AddContainers(std::string_view bytes, std::string& error) {
    ItemContainers containers;
    if (!ItemContainers::parse(bytes, *this, containers, error))
        return false;
    m_containers = std::make_shared<const ItemContainers>(std::move(containers));
    m_digest = Fold(m_digest, bytes);
    return true;
}

bool ItemCatalogue::AddCooking(std::string_view bytes, std::string& error) {
    CookingTable cooking;
    if (!CookingTable::parse(bytes, *this, cooking, error))
        return false;
    m_cooking = std::make_shared<const CookingTable>(std::move(cooking));
    m_digest = Fold(m_digest, bytes);
    return true;
}

bool ItemCatalogue::AddMaking(std::string_view bytes, std::string& error) {
    MakingTable making;
    if (!MakingTable::parse(bytes, *this, making, error))
        return false;
    m_making = std::make_shared<const MakingTable>(std::move(making));
    m_digest = Fold(m_digest, bytes);
    return true;
}

const ItemDefinition* ItemCatalogue::FindByName(std::string_view name) const {
    const auto it = m_items.find(name);
    return it == m_items.end() ? nullptr : &it->second;
}
const ItemDefinition* ItemCatalogue::CellItem() const {
    for (const auto& [name, item] : m_items)
        if (item.kind == ItemKind::Cell)
            return &item;
    return nullptr;
}
const ItemDefinition* ItemCatalogue::FindByType(std::uint32_t type) const {
    const auto it = m_types.find(type);
    return it == m_types.end() ? nullptr : FindByName(it->second);
}
const ItemDefinition* ItemCatalogue::FindByContainerId(std::string_view id) const {
    for (const auto& [name, item] : m_items)
        if (item.container_id == id)
            return &item;
    return nullptr;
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
