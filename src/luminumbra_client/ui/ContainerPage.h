#pragma once

// Fills data/ui/container.rml. The page holds a fixed number of rows, because buttons are
// bound when a document loads.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Rml {
class ElementDocument;
}

namespace Luminumbra::Client::UI {

struct ContainerView {
    static constexpr std::size_t kMaxRows = 16; // as many as container.rml has

    // One place of the container. Row i is place i, so an empty one keeps its row.
    struct Row {
        std::string name; // empty: nothing lies there
        std::uint32_t count = 0;
        std::uint32_t item = 0; // world::ContainerItemTag of what is shown
        bool can_take = false;
        bool operator==(const Row&) const = default;
    };
    std::string title;
    std::vector<Row> rows;
    std::string load;   // how heavy the contents are
    std::string held;   // what the hand holds
    std::string notice; // why something is not possible, or that the lid still moves
    bool can_store = false;
    bool operator==(const ContainerView&) const = default;
};

void DrawContainer(Rml::ElementDocument& page, const ContainerView& view);

} // namespace Luminumbra::Client::UI
