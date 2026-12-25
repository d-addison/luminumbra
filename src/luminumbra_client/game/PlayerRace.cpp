#include "game/PlayerRace.h"

#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/SystemConfig.h"

#include <algorithm>

#include <fstream>
#include <iterator>
#include <system_error>

#include <nlohmann/json.hpp>

namespace Luminumbra::Client {

bool PlayerRace::Load(const std::filesystem::path& root, std::vector<std::string>& errors) {
    luminumbra::game::RaceBodies table;
    if (!table.Read(root, errors)) {
        m_table = {};
        return false;
    }
    m_table = std::move(table);
    return true;
}

std::size_t PlayerRace::LoadModelsLogged(const std::filesystem::path& root,
                                         CharacterModels& models) const {
    std::vector<std::string> errors;
    const auto made = models.Load(root, m_table, errors);
    for (const auto& error : errors)
        LUMINUMBRA_CORE_WARN("{}", error);
    return made;
}

void PlayerRace::LoadLogged(const std::filesystem::path& root) {
    std::vector<std::string> errors;
    if (!Load(root, errors)) {
        for (const auto& error : errors)
            LUMINUMBRA_CORE_ERROR("Race bodies: {}", error);
        LUMINUMBRA_CORE_ERROR("Every race keeps the default body");
    }
}

namespace {
constexpr const char* kChoiceSchema = "luminumbra.player_character.v1";
}

std::vector<std::string> PlayerRace::Startable() const {
    return m_table.Startable();
}

bool PlayerRace::TryChoose(std::string_view id) {
    const auto startable = Startable();
    if (std::ranges::find(startable, id) == startable.end())
        return false;
    Choose(id);
    return true;
}

bool PlayerRace::ReadChoice(const std::filesystem::path& file, std::vector<std::string>& errors) {
    std::error_code ignored;
    if (!std::filesystem::exists(file, ignored))
        return true;
    std::ifstream input(file, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    const auto document = nlohmann::json::parse(text, nullptr, false);
    const auto race = document.is_object() ? document.find("race") : document.end();
    if (!document.is_object() || document.value("schema", std::string()) != kChoiceSchema ||
        race == document.end() || !race->is_string()) {
        errors.push_back(file.string() + ": not a character choice; keeping the current one");
        return false;
    }
    if (!TryChoose(race->get<std::string>())) {
        errors.push_back(file.string() + ": the race '" + race->get<std::string>() +
                         "' is locked or unknown; keeping the current choice");
        return false;
    }
    return true;
}

std::filesystem::path PlayerRace::ChoiceFile() {
    const auto settings = luminumbra::core::SystemConfig::DefaultUserOverlayPath();
    return settings.empty() ? std::filesystem::path{}
                            : settings.parent_path() / "player_character.json";
}

bool PlayerRace::Pick(std::string_view id, const std::filesystem::path& file, std::string& error) {
    const std::string before = m_id;
    if (!TryChoose(id)) {
        error = "a new player cannot begin as '" + std::string(id) + "'";
        return false;
    }
    if (!WriteChoice(file, error)) {
        m_id = before;
        return false;
    }
    return true;
}

void PlayerRace::LoadChoiceLogged() {
    const auto file = ChoiceFile();
    if (file.empty())
        return;
    std::vector<std::string> errors;
    ReadChoice(file, errors);
    for (const auto& error : errors)
        LUMINUMBRA_CORE_WARN("Character choice: {}", error);
}

bool PlayerRace::WriteChoice(const std::filesystem::path& file, std::string& error) const {
    namespace fs = std::filesystem;
    if (m_id.empty()) {
        error = "no race is chosen";
        return false;
    }
    std::error_code code;
    fs::create_directories(file.parent_path(), code);
    const auto temporary = fs::path(file).concat(".tmp");
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output << nlohmann::json{{"schema", kChoiceSchema}, {"race", m_id}}.dump(2) << '\n';
        if (!output) {
            error = "cannot write " + temporary.string();
            return false;
        }
    }
    fs::rename(temporary, file, code);
    if (code) {
        error = "cannot replace " + file.string() + ": " + code.message();
        fs::remove(temporary, code);
        return false;
    }
    return true;
}

float PlayerRace::HearthEyeHeight(float fallback) const {
    return HasEntry() ? static_cast<float>(Body().eye_height_mm) / 1000.0f : fallback;
}

} // namespace Luminumbra::Client
