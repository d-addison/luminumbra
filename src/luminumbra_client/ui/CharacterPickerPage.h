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

// Draws the picker and keeps it drawn as it moves. `moved` runs after each move (for a sound).
// Both stay alive with the document's listeners, so `picker` is shared.
void BindCharacter(Rml::ElementDocument& page,
                   const std::shared_ptr<CharacterPicker>& picker,
                   std::function<void()> moved);

// The key a page event carries (Rml::Input::KeyIdentifier), as the picker reads it.
[[nodiscard]] CharacterKey CharacterKeyOf(int rml_key_identifier);

} // namespace Luminumbra::Client::UI
