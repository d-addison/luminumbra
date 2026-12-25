#pragma once

// The race the player in this client plays, and the body settings it brings. The table is data
// (data/common/game/races.json); without an entry the body is the one every player had before
// races existed.

#include "game/CharacterModels.h"
#include "luminumbra_common/game/RaceBodies.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client {

class PlayerRace {
public:
    // Reads the table below `root`. False, with the problems in `errors`, leaves the default
    // body for every race.
    bool Load(const std::filesystem::path& root, std::vector<std::string>& errors);
    // Reads the table and logs every problem, for the places that cannot act on them.
    void LoadLogged(const std::filesystem::path& root);

    // Loads the installed character models for these races and logs what cannot be used.
    std::size_t LoadModelsLogged(const std::filesystem::path& root, CharacterModels& models) const;

    // An id without an entry still counts as chosen: it keeps the default body.
    void Choose(std::string_view id) {
        m_id = std::string(id);
    }

    // The races a new player may begin as, in table order: the entries with "selectable": true.
    // Every other race is locked.
    [[nodiscard]] std::vector<std::string> Startable() const;
    // Chooses `id` only if a new player may begin as it. False, changing nothing, for a locked or
    // unknown race.
    bool TryChoose(std::string_view id);
    // The choice is stored with the player on this machine, in a small file next to the user
    // settings (not in any world save). A missing file leaves the choice as it is; a file naming a
    // race that is locked or unknown is reported and also leaves it.
    bool ReadChoice(const std::filesystem::path& file, std::vector<std::string>& errors);
    // Where this machine keeps it: next to the user settings. Empty without a user directory.
    [[nodiscard]] static std::filesystem::path ChoiceFile();
    // Reads ChoiceFile and logs what cannot be used.
    void LoadChoiceLogged();
    // Writes the choice atomically. False, with the reason in `error`, when it cannot.
    bool WriteChoice(const std::filesystem::path& file, std::string& error) const;
    [[nodiscard]] const std::string& id() const {
        return m_id;
    }
    [[nodiscard]] bool HasEntry() const {
        return m_table.Has(m_id);
    }
    [[nodiscard]] const luminumbra::game::RaceBody& Body() const {
        return m_table.Find(m_id);
    }
    [[nodiscard]] const luminumbra::game::RaceBodies& Table() const {
        return m_table;
    }
    // The eye height of a hearth capture: the race's when it has an entry, otherwise the
    // capture's own.
    [[nodiscard]] float HearthEyeHeight(float fallback) const;

private:
    luminumbra::game::RaceBodies m_table;
    std::string m_id;
};

} // namespace Luminumbra::Client
