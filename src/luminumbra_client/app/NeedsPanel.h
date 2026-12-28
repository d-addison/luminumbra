#pragma once

// Draws NeedsDisplay on the "needs_panel" of hud.rml. The page lists the rows: data-need names
// the need, data-low and data-bad are percentages, data-cue is a sound event for getting worse.

#include "NeedsUse.h"

#include <string>
#include <string_view>

namespace Rml {
class Element;
}

namespace Luminumbra::Client::App {

// No values hide the panel. Returns the sound event to play, usually empty.
[[nodiscard]] std::string UpdateNeedsPanel(Rml::Element& panel,
                                           NeedsDisplay& display,
                                           const std::optional<NeedValues>& values,
                                           std::string_view world,
                                           double now);

} // namespace Luminumbra::Client::App
