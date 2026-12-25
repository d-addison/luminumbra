#include "ui/CharacterPicker.h"

#include <algorithm>
#include <cctype>

namespace Luminumbra::Client::UI {

std::string CharacterName(std::string_view id) {
    std::string name(id);
    bool word_start = true;
    for (char& c : name) {
        if (c == '_') {
            c = ' ';
            word_start = true;
            continue;
        }
        if (word_start)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        word_start = c == ' ';
    }
    return name;
}

void CharacterPicker::Reset(const CharacterOptions& options) {
    m_choices.clear();
    for (const auto& id : options.startable) {
        const bool seen = std::ranges::any_of(
            m_choices, [&](const CharacterChoice& listed) { return listed.id == id; });
        if (!id.empty() && !seen)
            m_choices.push_back({id, CharacterName(id)});
    }
    m_shown = 0;
    Show(options.current);
}

const CharacterChoice* CharacterPicker::Shown() const {
    return m_shown < m_choices.size() ? &m_choices[m_shown] : nullptr;
}

const CharacterChoice* CharacterPicker::Neighbour(int direction) const {
    if (!HasArrows())
        return nullptr;
    const auto count = static_cast<long long>(m_choices.size());
    const long long next =
        (static_cast<long long>(m_shown) + (direction < 0 ? -1 : 1) + count) % count;
    return &m_choices[static_cast<std::size_t>(next)];
}

bool CharacterPicker::Step(int direction) {
    const auto* next = Neighbour(direction);
    if (!next)
        return false;
    m_shown = static_cast<std::size_t>(next - m_choices.data());
    return true;
}

bool CharacterPicker::Press(CharacterKey key) {
    switch (key) {
        case CharacterKey::Left:
            Step(-1);
            return true;
        case CharacterKey::Right:
            Step(1);
            return true;
        case CharacterKey::Other:
            break;
    }
    return false;
}

bool CharacterPicker::Show(std::string_view id) {
    const auto found = std::ranges::find_if(
        m_choices, [&](const CharacterChoice& listed) { return listed.id == id; });
    if (found == m_choices.end())
        return false;
    m_shown = static_cast<std::size_t>(found - m_choices.begin());
    return true;
}

} // namespace Luminumbra::Client::UI
