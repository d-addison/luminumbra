#include "BodyNeeds.h"
#include "GameSession.h"
#include "Hearths.h"
#include "LivingDanger.h"

namespace Luminumbra::world {

struct GameSession::PlayModules {
    Hearths hearths;
    LivingDanger danger;
    BodyNeedsModule needs{hearths, danger};
};

bool GameSession::RegisterPlayModules(std::string& error) {
    if (m_playModules) {
        error = "The play modules are already registered";
        return false;
    }
    // Kept after a refusal: a part that joined still refers to it.
    m_playModules = std::make_shared<PlayModules>();
    return m_playModules->hearths.Register(*this, error) &&
           m_playModules->danger.Register(*this, error) &&
           m_playModules->needs.Register(*this, error);
}

std::span<const Hearth> GameSession::PlacedHearths() const {
    return m_playModules ? std::span<const Hearth>(m_playModules->hearths.All())
                         : std::span<const Hearth>();
}

} // namespace Luminumbra::world
