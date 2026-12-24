#pragma once

// What hands and strikes look and sound like, for every player of the shown world. It reads the
// committed bodies and the combat log of the session and never writes to either, so it works the
// same in one's own, a hosted and a visited world.

#include "app/KitGroundDraws.h"
#include "audio/BodyActionSounds.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/MeleeClock.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace Luminumbra::Rendering {
class Camera;
}
namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client::App {

class HandsPresentation {
public:
    // Call it once per frame after the ticks and the camera, before `parts` takes its snapshot.
    // Moves the held parts and returns the sounds that began. `own` is the body behind the
    // camera, or empty when the camera is elsewhere. `profile` is the one of the players.
    [[nodiscard]] std::vector<Audio::WorldSound>
    Update(world::GameSession& session,
           const luminumbra::body::BodyProfile& profile,
           const std::optional<luminumbra::body::BodyKey>& own,
           const Rendering::Camera& camera,
           KitGroundDraws& parts);
    // The world is gone. What the next one did before it was shown stays silent.
    void Forget();

private:
    struct Arm {
        luminumbra::body::BodyKey key;
        luminumbra::body::MeleeState melee;
        bool seen = false;
    };
    void Hear(world::GameSession& session,
              const KitGroundDraws& parts,
              std::vector<Audio::WorldSound>& out);

    Audio::CustodySounds m_custody;
    std::vector<Arm> m_arms;
    std::optional<std::uint64_t> m_heard; // the last serial of the combat log
};

} // namespace Luminumbra::Client::App
