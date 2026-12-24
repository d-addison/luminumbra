#pragma once

#include "BodySounds.h"

#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/BodyState.h"

#include <glm/vec3.hpp>

#include <map>
#include <span>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

struct RemoteBodyUpdate {
    BodySoundUpdate events;
    // The newest state of each audible body, for sounds that last. Nearest first.
    std::vector<luminumbra::body::BodyState> present;
};

// The bodies of other players, heard from the committed states the server sent. It
// predicts nothing. States may arrive in any order, several or none per frame.
// Leave the local body out: it has its own timeline.
class RemoteBodySounds {
public:
    static constexpr float kRangeM = 45.0f;
    static constexpr std::size_t kMaxBodies = 8; // The nearest ones.
    static constexpr float kSilentAfterS = 0.5f; // Without a new state.

    [[nodiscard]] RemoteBodyUpdate Observe(std::span<const luminumbra::body::BodyState> states,
                                           const glm::vec3& listener,
                                           float dt);
    void Clear() {
        m_bodies.clear();
    }

private:
    struct Body {
        BodySoundTimeline timeline;
        luminumbra::body::BodyState latest;
        float quiet_s = 0.0f;
    };
    using Key = std::pair<std::uint8_t, std::pair<std::uint64_t, std::uint32_t>>;
    std::map<Key, Body> m_bodies;
};

// Adds the states that a tick committed for every player but `own`. Call it after each tick.
void HearOtherPlayers(const luminumbra::body::BodyRegistry& roster,
                      const luminumbra::body::BodyKey& own,
                      std::vector<luminumbra::body::BodyState>& states);

} // namespace Luminumbra::Client
