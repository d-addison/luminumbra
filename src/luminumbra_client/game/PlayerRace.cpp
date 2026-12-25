#include "game/PlayerRace.h"

#include "luminumbra_common/core/Log.h"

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

void PlayerRace::LoadLogged(const std::filesystem::path& root) {
    std::vector<std::string> errors;
    if (!Load(root, errors)) {
        for (const auto& error : errors)
            LUMINUMBRA_CORE_ERROR("Race bodies: {}", error);
        LUMINUMBRA_CORE_ERROR("Every race keeps the default body");
    }
}

float PlayerRace::HearthEyeHeight(float fallback) const {
    return HasEntry() ? static_cast<float>(Body().eye_height_mm) / 1000.0f : fallback;
}

} // namespace Luminumbra::Client
