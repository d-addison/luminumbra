#pragma once

#include "containers/ContainerTypes.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::game {
// Exact item-name bytes; zero is reserved and is refused by the catalogue.
constexpr std::uint32_t ItemTypeId(std::string_view name) {
    std::uint32_t hash = 2166136261u;
    for (const char byte : name)
        hash = (hash ^ static_cast<unsigned char>(byte)) * 16777619u;
    return hash;
}

// A render reference names one part of a pinned kit as "<kit key>:<part id>", for example
// "atlas-fixture-v1:fern". The key is the versioned parts-library bundle key.
struct ItemRender {
    std::string model_id;
    std::uint32_t material_id = 0;
};
enum class ItemKind : std::uint8_t {
    Plain,
    Tool,
    Food,
    Cell
};
enum class FoodState : std::uint8_t {
    Raw,
    Cooked,
    Dried,
    Burnt,
    Spoiled
};

using Luminumbra::Containers::ItemState;

struct FoodStatus {
    FoodState state;
    std::string_view id;
};

// The tag that a loose power cell carries in the container tables; a charger lets only this in.
inline constexpr const char* kCellTag = "power_cell";

// The balance numbers of the one power-cell item, all read from the catalogue file.
struct CellRules {
    // Whole charge units a full cell holds.
    std::uint32_t capacity = 0;
    // Progress that makes one whole unit. A cell below capacity keeps less than this over.
    std::uint32_t progress_per_unit = 0;
    // Simulation ticks between two accepted crank turns, and the units one turn gives.
    std::uint32_t crank_cooldown_ticks = 0;
    std::uint32_t crank_units = 0;

    // Every number that a saved cell can break: charge and progress against this definition.
    // The format bounds (serial, damage, stamp) are checked by the state itself.
    [[nodiscard]] bool Allows(const Luminumbra::Containers::CellState& cell) const {
        if (!cell.Valid()) {
            return false;
        }
        if (!cell.present()) {
            return true;
        }
        return cell.charge <= capacity && cell.progress < progress_per_unit &&
               (cell.charge < capacity || cell.progress == 0);
    }
};

// A tool with one cell socket. Speeds are thousandths of the ordinary work speed.
struct SocketRules {
    std::uint32_t hand_speed_milli = 0;
    std::uint32_t powered_speed_milli = 0;
    std::uint32_t charge_per_use = 0;
    // A copy of the rules of the cell that fits, set once the whole catalogue is read.
    CellRules cell;
};

// Work that takes this many ticks before the tool's own speed applies.
inline constexpr std::uint32_t kBaseWorkTicks = 6;
inline constexpr std::uint32_t kMaxSpeedMilli = 1'000'000;

struct ItemDefinition {
    std::string id;
    std::uint32_t type = 0;
    std::string container_id; // Derived stack key. The saved type still hashes id.
    std::uint32_t mass_g = 0;
    std::uint32_t volume_ml = 0;
    std::uint32_t despawn_after = 0;
    std::uint32_t payload = 0;
    std::optional<ItemRender> render;
    // Optional in the file. The physical material that it sounds like; empty is silent.
    std::string sound;
    // Optional in the file. How it looks while no model is installed; empty is a plain box.
    std::string fallback;
    // Optional in the file. The food that eating it gives, in thousandths of a full stomach.
    // Zero: it cannot be eaten.
    std::uint32_t food_milli = 0;
    // How many share one place of a container or a pack.
    std::uint32_t stack = Luminumbra::Containers::kMaxStackCount;
    ItemKind kind = ItemKind::Plain;
    std::string tool_action;
    std::uint8_t wear_per_use = 0;
    std::string repair_material;
    FoodState food_state = FoodState::Raw;
    std::uint32_t keep_ticks = 0;
    std::string spoils_into; // empty means the same item in the spoiled state
    // Only for the cell item. A cell is repaired with `repair_material` when it is damaged.
    std::optional<CellRules> cell;
    // Only for a tool with a cell socket.
    std::optional<SocketRules> socket;

    [[nodiscard]] bool Accepts(ItemState state, std::uint32_t despawn) const {
        using Luminumbra::Containers::ItemStateKind;
        if (kind == ItemKind::Cell) {
            return despawn == 0 && cell && state.Fits(ItemStateKind::Cell) &&
                   cell->Allows(state.cell);
        }
        if (kind == ItemKind::Tool && socket) {
            return despawn == 0 && state.Fits(ItemStateKind::SocketTool) &&
                   socket->cell.Allows(state.cell) && state.cell.damaged == 0;
        }
        if (kind == ItemKind::Tool) {
            return despawn == 0 && state.Fits(ItemStateKind::Condition);
        }
        return state.Fits(kind == ItemKind::Food ? ItemStateKind::Batch : ItemStateKind::None);
    }
    [[nodiscard]] ItemState NewState(std::uint64_t tick) const;
    [[nodiscard]] std::optional<FoodStatus> FoodAt(ItemState state, std::uint64_t tick) const;
    [[nodiscard]] bool Spoiled(ItemState state, std::uint64_t tick) const;
};

// Thousandths of full speed. A worn-out tool still works.
[[nodiscard]] std::uint32_t WorkSpeedMilli(std::uint32_t condition);
[[nodiscard]] ItemState AfterUse(const ItemDefinition& item, ItemState state, bool succeeded);

// ceil(base * 1000 * 1000 / (speed * WorkSpeedMilli(condition))), at least one tick.
[[nodiscard]] std::uint32_t WorkTicks(std::uint32_t speed_milli, std::uint32_t condition);

// How long one piece of work with this tool takes, from the tool as it is right now.
// `powered` is true when a cell with enough charge is installed.
struct WorkQuote {
    std::uint32_t ticks = kBaseWorkTicks;
    bool powered = false;
};
// A tool without a socket works at the ordinary speed of 1000.
[[nodiscard]] WorkQuote QuoteWork(const ItemDefinition& tool, ItemState state);
// The state after one successful powered action: wear as AfterUse, then the charge cost of a
// powered quote. A tool without a socket, or a quote that was not powered, spends no charge.
[[nodiscard]] ItemState AfterWork(const ItemDefinition& tool, ItemState state, bool powered);

inline constexpr std::uint32_t kMaxFoodMilli = 1000;

struct ItemContainers;
class CookingTable;
class MakingTable;

struct KitPartReference {
    std::string_view kit, part;
};
// Splits a render model_id. Empty when the id is not "<kit key>:<part id>", where the key
// matches [a-z][a-z0-9_-]*-v<digits>(.<digits>)* and the part [a-z][a-z0-9_]*, each at most
// 64 bytes, as in tools/assets/parts_library.py and asset_kit.py.
[[nodiscard]] std::optional<KitPartReference> ParseKitPartReference(std::string_view model_id);

// The kit parts that render references may resolve to. A kit is present only with its
// recorded manifest pin, the SHA-256 of the exact reviewed manifest bytes.
class PinnedKitParts {
public:
    static constexpr std::size_t kMaxBytes = 4 * 1024 * 1024;
    // Records the part IDs of one kit under its manifest pin. Refuses a malformed key, pin or
    // part ID and a key that is already present.
    bool
    Add(std::string key, std::string pin, const std::set<std::string>& parts, std::string& error);
    // Reads `pins.json` and each reviewed `manifests/<key>.json` from a parts-library
    // directory. Every manifest must match the size and SHA-256 recorded for the kit's
    // `manifest.json` member. Transactional: failure leaves out unchanged.
    static bool
    LoadPartsLibrary(const std::filesystem::path& library, PinnedKitParts& out, std::string& error);
    // The manifest pin of a kit key, or null when the kit is not pinned.
    [[nodiscard]] const std::string* Pin(std::string_view key) const;
    [[nodiscard]] bool Contains(std::string_view key, std::string_view part) const;

private:
    struct Kit {
        std::string pin;
        std::set<std::string, std::less<>> parts;
    };
    std::map<std::string, Kit, std::less<>> m_kits;
};

class ItemCatalogue {
public:
    static constexpr std::size_t kMaxBytes = 1'048'576;
    static constexpr std::size_t kMaxItems = 4096;
    static constexpr const char* kSchema = "luminumbra.game.items.v1";
    static constexpr const char* kRelativePath = "data/common/items/items.json";
    // Strict, transactional parsing/loading: failure leaves out unchanged.
    static bool parse(std::string_view bytes, ItemCatalogue& out, std::string& error);
    static bool load(const std::filesystem::path& path, ItemCatalogue& out, std::string& error);
    // The catalogue under a data root, with the containers beside it if there are any. Null
    // without an error where none is installed.
    [[nodiscard]] static std::shared_ptr<const ItemCatalogue>
    Installed(const std::filesystem::path& root, std::string& error);
    // A game needs an installed catalogue admitted against the runtime's reviewed parts.
    [[nodiscard]] static std::shared_ptr<const ItemCatalogue>
    ForGame(const std::filesystem::path& root, std::string& error);
    // Equal for equal files. Worlds that share a session need the same one.
    [[nodiscard]] std::uint64_t Digest() const {
        return m_digest;
    }
    [[nodiscard]] const ItemDefinition* FindByName(std::string_view name) const;
    // The one power-cell definition, or null when the catalogue has none.
    [[nodiscard]] const ItemDefinition* CellItem() const;
    [[nodiscard]] const ItemDefinition* FindByType(std::uint32_t type) const;
    // The item that a container calls by this name.
    [[nodiscard]] const ItemDefinition* FindByContainerId(std::string_view id) const;
    // Null when no containers were read.
    [[nodiscard]] const std::shared_ptr<const ItemContainers>& Containers() const {
        return m_containers;
    }
    // Reads the containers of this catalogue; Digest() covers them from then on.
    bool AddContainers(std::string_view bytes, std::string& error);
    // Null when no cooking table was read.
    [[nodiscard]] const std::shared_ptr<const CookingTable>& Cooking() const {
        return m_cooking;
    }
    // Reads what a fire does to the items; Digest() covers it from then on.
    bool AddCooking(std::string_view bytes, std::string& error);
    // Null when no making table was read.
    [[nodiscard]] const std::shared_ptr<const MakingTable>& Making() const {
        return m_making;
    }
    // Reads what hands and fire make and how a repair goes; Digest() covers it from then on.
    // Read it after the cooking table, so a catalogue's digest folds its files in one order.
    bool AddMaking(std::string_view bytes, std::string& error);
    // Every type with the ID of its item, in ascending order.
    [[nodiscard]] const std::map<std::uint32_t, std::string>& Types() const {
        return m_types;
    }
    // Items whose render reference names exactly this model_id, in item ID order.
    [[nodiscard]] std::vector<const ItemDefinition*> FindByModel(std::string_view model_id) const;
    // Admits a render reference only when it resolves to a part of a pinned kit. The overload
    // without pins has none, so it refuses every render reference.
    [[nodiscard]] bool ValidateGameAdmission(const PinnedKitParts& pinned,
                                             std::string& error) const;
    [[nodiscard]] const Luminumbra::Containers::ItemTraitsTable& ContainerTraits() const {
        return m_containerTraits;
    }
    [[nodiscard]] bool ValidateGameAdmission(std::string& error) const;

private:
    std::map<std::string, ItemDefinition, std::less<>> m_items;
    std::map<std::uint32_t, std::string> m_types;
    std::uint64_t m_digest = 0;
    std::shared_ptr<const ItemContainers> m_containers;
    std::shared_ptr<const CookingTable> m_cooking;
    std::shared_ptr<const MakingTable> m_making;
    Luminumbra::Containers::ItemTraitsTable m_containerTraits;
};

// Engine worlds without game content use numeric types directly.
[[nodiscard]] inline bool AdmitsItemType(const ItemCatalogue* items, std::uint32_t type) {
    return !items || items->FindByType(type);
}
} // namespace luminumbra::game
