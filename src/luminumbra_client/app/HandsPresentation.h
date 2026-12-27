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
    // Call it once per frame after the ticks. Returns the sounds that began. `profile` is the
    // one of the players, and `parts` knows what the items are made of. `seconds` is the time
    // since the last call.
    [[nodiscard]] std::vector<Audio::WorldSound>
    Update(world::GameSession& session,
           const luminumbra::body::BodyProfile& profile,
           const KitGroundDraws& parts,
           float seconds = 0.0f,
           std::span<const Audio::StructureSurface> structures = {});
    // Where every held and every flying item is, by the arms of the last Update. `own` is the body
    // behind the camera, or empty when the camera is elsewhere. `own_hand` is where the own
    // body's hand socket is when it is drawn with a model; the own item is held there and not in
    // front of the camera.
    [[nodiscard]] std::vector<HeldPart>
    Held(const world::GameSession& session,
         const std::optional<luminumbra::body::BodyKey>& own,
         const Rendering::Camera& camera,
         const std::optional<glm::dvec3>& own_hand = std::nullopt) const;
    // The world is gone. What the next one did before it was shown stays silent.
    void Forget();

private:
    struct Arm {
        luminumbra::body::BodyKey key;
        luminumbra::body::MeleeState melee;
        bool seen = false;
    };
    void HearLandings(const world::GameSession& session,
                      const KitGroundDraws& parts,
                      std::vector<Audio::WorldSound>& out);
    void Hear(world::GameSession& session,
              const KitGroundDraws& parts,
              std::span<const Audio::StructureSurface> structures,
              std::vector<Audio::WorldSound>& out);

    Audio::CustodySounds m_custody;
    std::vector<Arm> m_arms;
    std::optional<std::uint64_t> m_heard; // the last serial of the combat log
    std::uint64_t m_tick = 0;             // the last tick whose landings were heard
    float m_since_tick = 0.0f;            // seconds
};

} // namespace Luminumbra::Client::App
