#pragma once

#include "../destruction/FractureSet.h"
#include "containers/ContainerTypes.h"

#include <cstdint>
#include <filesystem>
#include <map>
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
struct ItemDefinition {
    std::string id;
    std::uint32_t type = 0;
    std::string container_id; // Derived stack key. The saved type still hashes id.
    std::uint32_t mass_g = 0;
    std::uint32_t volume_ml = 0;
    std::uint32_t despawn_after = 0;
    std::uint32_t payload = 0;
    std::optional<ItemRender> render;
};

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
    // Resolve saved fracture identities on a fresh host without loading render assets.
    static bool LoadInstalledFractures(const std::filesystem::path& root,
                                       Luminumbra::Destruction::FractureLibrary& library,
                                       std::string& error);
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
    [[nodiscard]] const ItemDefinition* FindByName(std::string_view name) const;
    [[nodiscard]] const ItemDefinition* FindByType(std::uint32_t type) const;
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
    Luminumbra::Containers::ItemTraitsTable m_containerTraits;
};
} // namespace luminumbra::game
