#pragma once

// Fills data/ui/container.rml: a grid for the chest, a grid for the pack and the hand. The page
// holds a fixed number of places, because buttons are bound when a document loads.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Rml {
class ElementDocument;
}

namespace Luminumbra::Client::UI {

enum class ItemSide : std::uint8_t {
    Chest,
    Pack,
    Hand
};

struct ItemSpot {
    ItemSide side = ItemSide::Chest;
    std::uint32_t slot = 0; // 0 for the hand
    bool operator==(const ItemSpot&) const = default;
};

// "pack:3", as the page's buttons say it, or an element id that starts with "pack_3". Nothing
// for other text and for places that the page does not have.
[[nodiscard]] std::optional<ItemSpot> ReadSpot(std::string_view text);

struct ContainerView {
    // As many as container.rml has.
    static constexpr std::size_t kMaxRows = 16;
    static constexpr std::size_t kPackPlaces = 12;

    // One place. Row i is place i, so an empty one keeps its row.
    struct Row {
        std::string name; // empty: nothing lies there
        std::uint32_t count = 0;
        std::uint32_t item = 0; // world::ContainerItemTag of what is shown
        std::string picture{};  // an image source of the page
        std::string shape{};    // the colour class of a drawn picture
        bool can_move = false;  // by a click
        bool can_eat = false;
        bool lit = false; // it just arrived
        bool operator==(const Row&) const = default;
    };
    std::string title{}; // empty: only the pack is shown
    std::vector<Row> rows{};
    std::vector<Row> pack{};
    Row hand{};
    std::string load{};      // how heavy the chest's contents are
    std::string pack_load{}; // how many places are taken
    std::string notice{};    // why something is not possible, or that the lid still moves
    bool pack_full = false;
    bool can_take_all = false;
    bool operator==(const ContainerView&) const = default;

    [[nodiscard]] const Row* At(const ItemSpot& spot) const;
};

void DrawContainer(Rml::ElementDocument& page, const ContainerView& view);

// What a player does on the page besides pressing its buttons.
struct ContainerPageActions {
    std::function<void(ItemSpot from, ItemSpot to)> drop; // dragged from one place to another
    std::function<void(ItemSpot)> hold;
    std::function<void(ItemSpot)> eat;
    std::function<void()> take_all;
};
// Once for each loaded document. The actions must outlive it. Also puts the focus on a place.
void BindContainer(Rml::ElementDocument& page, ContainerPageActions actions);

} // namespace Luminumbra::Client::UI
