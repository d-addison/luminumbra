#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>

namespace luminumbra::core {

// A place on the screen: -1 is the left or top edge, 0 the centre, 1 the right or bottom edge.
// Offsets are density-independent and point inward from an edge, or right/down from the centre.
struct HudAnchor {
    int horizontal = -1;
    int vertical = -1;
    float x = 0.0f;
    float y = 0.0f;
    bool operator==(const HudAnchor&) const = default;
};

// The player's changes to one element. An empty anchor keeps the element's declared place.
struct HudPlacement {
    std::optional<HudAnchor> anchor;
    float scale = 1.0f;
    float opacity = 1.0f;
    bool visible = true;
    bool operator==(const HudPlacement&) const = default;
};

// Saved in-game display layout (client only, never hashed). Records of unknown elements are
// kept, so a layout survives an element that is temporarily absent.
struct HudSettings {
    static constexpr std::size_t kRecordLimit = 128;
    static constexpr std::size_t kIdLimit = 128;
    static constexpr float kMinScale = 0.5f;
    static constexpr float kMaxScale = 2.0f;
    static constexpr float kMinOpacity = 0.3f;
    static constexpr float kOffsetLimit = 10000.0f;
    float scale = 1.0f; // Multiplies ui_scale for the in-game display only.
    std::map<std::string, HudPlacement> elements;
    bool operator==(const HudSettings&) const = default;
};

} // namespace luminumbra::core
