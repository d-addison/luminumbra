#pragma once

// Fills data/ui/play_together.rml. The page holds a fixed number of rows, because buttons are
// bound when a document loads.

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace Rml {
class ElementDocument;
}

namespace Luminumbra::Client::UI {

inline constexpr std::size_t kTogetherServerRows = 8;
inline constexpr std::size_t kTogetherHostedRows = 6;
inline constexpr std::size_t kTogetherOwnRows = 6;

struct PlayTogetherView {
    struct Row {
        // An endpoint or a world id. It is not shown.
        std::string id;
        // Names come from other computers and are shown as plain text.
        std::string name;
        std::string detail;
        bool enabled = false;
        bool operator==(const Row&) const = default;
    };
    std::string activity;
    std::string notice;
    std::optional<float> progress;
    // Something is under way: only Cancel makes sense.
    bool busy = false;
    bool can_join_as_new = false;
    std::vector<Row> servers;
    std::string servers_note;
    std::vector<Row> hosted;
    std::string hosted_note;
    // Single-player worlds. Hosting one makes a copy.
    std::vector<Row> own;
    std::string own_note;
    bool operator==(const PlayTogetherView&) const = default;
};

void DrawPlayTogether(Rml::ElementDocument& page, const PlayTogetherView& view);

// The value of a form control on the page, or empty.
[[nodiscard]] std::string ReadPlayTogetherField(Rml::ElementDocument& page, const std::string& id);

} // namespace Luminumbra::Client::UI
