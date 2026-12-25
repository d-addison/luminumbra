#pragma once

// Shows a CharacterPicker on the character group of data/ui/world_creation.rml and moves it with
// a click on an arrow, with Left and Right (the controller's pad arrives as arrow keys), without
// touching the text fields of the page.

#include "ui/CharacterPicker.h"

#include <functional>
#include <memory>

namespace Rml {
class ElementDocument;
}

namespace Luminumbra::Client::UI {

// Writes the shown race, hides the arrows with fewer than two races, and hides the whole group
// without any. Safe on a page that has no character group.
void DrawCharacter(Rml::ElementDocument& page, const CharacterPicker& picker);

// The name the page's live picture is loaded under (see .character-figure.live in the style
// sheet).
inline constexpr const char* kLiveCharacterTexture = "live_character";

// Draws the picker and keeps it drawn as it moves. `moved` runs after each move (for a sound).
// `dragged`, when given, runs with the pixels the pointer moves across the figure while a button
// is held (right is positive), to turn the live figure by hand. Both stay alive with the
// document's listeners, so `picker` is shared.
void BindCharacter(Rml::ElementDocument& page,
                   const std::shared_ptr<CharacterPicker>& picker,
                   std::function<void()> moved,
                   const std::function<void(float)>& dragged = {});

// The key a page event carries (Rml::Input::KeyIdentifier), as the picker reads it.
[[nodiscard]] CharacterKey CharacterKeyOf(int rml_key_identifier);

} // namespace Luminumbra::Client::UI
