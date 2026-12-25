#pragma once

// The character screen of a new world, "one at a time": one large character with an arrow to each
// neighbour. Only the races a new player may begin as are listed; a locked race is not shown at
// all. This is the part that holds the choice and the keys. data/ui/world_creation.rml and
// CharacterPickerPage.cpp show it.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::UI {

struct CharacterChoice {
    // The race id, as the race table spells it.
    std::string id;
    // What the screen calls it.
    std::string name;
    bool operator==(const CharacterChoice&) const = default;
};

// "lowhead" is shown as "Lowhead".
[[nodiscard]] std::string CharacterName(std::string_view id);

// What the screen asks the game for when it opens.
struct CharacterOptions {
    // The races a new player may begin as, in table order.
    std::vector<std::string> startable;
    // The race chosen now.
    std::string current;
};

enum class CharacterKey {
    Left,
    Right,
    Other
};

class CharacterPicker {
public:
    // Lists `options.startable` and shows `options.current`, or the first one when the current
    // race is not among them.
    void Reset(const CharacterOptions& options);

    [[nodiscard]] std::size_t Count() const {
        return m_choices.size();
    }
    [[nodiscard]] const std::vector<CharacterChoice>& Choices() const {
        return m_choices;
    }
    // Null when no race may be started.
    [[nodiscard]] const CharacterChoice* Shown() const;
    // The arrows are shown only when there is somewhere to go.
    [[nodiscard]] bool HasArrows() const {
        return m_choices.size() > 1;
    }
    // The race an arrow leads to: -1 is the one before the shown one, 1 the one after. Both
    // wrap. Null with fewer than two races.
    [[nodiscard]] const CharacterChoice* Neighbour(int direction) const;

    // Moves one race, wrapping. False, changing nothing, with fewer than two races.
    bool Step(int direction);
    // The arrow keys and the controller's pad, which the game turns into arrow keys. True when
    // the key moved the choice or belonged to the screen (so that a text field does not get it).
    bool Press(CharacterKey key);
    // Shows `id` if it is listed. False, changing nothing, otherwise.
    bool Show(std::string_view id);

private:
    std::vector<CharacterChoice> m_choices;
    std::size_t m_shown = 0;
};

} // namespace Luminumbra::Client::UI
