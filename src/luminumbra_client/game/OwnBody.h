#pragma once

// The player's own body in the first person view, drawn from an installed character model: arms,
// torso and legs of the same model other players see, with the triangles of the head left out of
// the view the player looks from. The model carries what the hand holds at its hand socket.
// Without an installed model nothing here does anything and the view stays as it was.

#include "app/PlayerFigure.h"
#include "app/SceneSkeletonOwner.h"
#include "game/CharacterModels.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/game/RaceBodies.h"

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace Luminumbra::Client::App {
class LocalBodySession;
}
namespace Luminumbra::Systems {
class PhysicsSystem;
}
namespace Luminumbra::Rendering {
class RenderPipeline;
struct BodyViewFrame;
} // namespace Luminumbra::Rendering

namespace Luminumbra::Client {

class OwnBody {
public:
    // How the committed body moves, for the clip: its ground speed, stance, and whether a hand
    // holds something. `wall_ahead` is for the wall pull clip.
    [[nodiscard]] static App::FigureMotion MotionOf(const luminumbra::body::BodyState& state,
                                                    const luminumbra::body::BodyProfile& profile,
                                                    bool wall_ahead = false);

    // The view `host` made for the committed body, drawing `figure` instead: its model matrix
    // scaled by the figure, the figure's own pose as the palette and the head range of the
    // full detail hidden. Null when there is no figure or no view. Remembers where the hand
    // socket is, for Hand().
    [[nodiscard]] std::shared_ptr<const Rendering::BodyViewFrame>
    Dress(const CharacterFigure* figure,
          const std::shared_ptr<const Rendering::BodyViewFrame>& host,
          const App::FigureMotion& motion,
          float seconds);

    // Where the hand socket is in the world, after the last Dress that made a frame.
    [[nodiscard]] const std::optional<glm::dvec3>& Hand() const {
        return m_hand;
    }
    [[nodiscard]] const App::ActionFrame* Action() const {
        return m_figure ? m_play.Action() : nullptr;
    }

    // Draws it: makes the entity the renderer draws the body on and selects the dressed view.
    // With nothing to draw it takes the body away again.
    void Show(entt::registry& scene,
              Rendering::RenderPipeline& pipeline,
              const CharacterFigure* figure,
              const std::shared_ptr<const Rendering::BodyViewFrame>& host,
              const App::FigureMotion& motion,
              float seconds);
    void Hide(entt::registry& scene, Rendering::RenderPipeline& pipeline);
    // Clears action clock and cached figure/session ownership when leaving a world or session.
    void ResetSession();

    // True when solid ground or a wall stands close ahead of the body at chest height: one short
    // ray, so call it once a frame at most. Bodies and loose objects do not count.
    // `probe` is the race's for the posture, from WallProbeOf: lower and longer when crouched.
    [[nodiscard]] static bool WallAhead(const Systems::PhysicsSystem& physics,
                                        const luminumbra::body::BodyState& state,
                                        const luminumbra::game::WallProbe& probe = {});
    // The same for a body standing at `feet` (metres) and facing `ahead`, which is flattened: the
    // one that another player's figure asks about.
    [[nodiscard]] static bool WallAheadOf(const Systems::PhysicsSystem& physics,
                                          const glm::vec3& feet,
                                          const glm::vec3& ahead,
                                          const luminumbra::game::WallProbe& probe = {});

    // Once a frame, after the player's own Present: shows the body of the race's player model
    // for the committed body of `player`, or takes it away when the race has none or the player
    // is not walking. `role` is Player, the body without its head, unless the view stands outside
    // the body (a capture), which needs the figure that another player sees.
    void Present(entt::registry& scene,
                 Rendering::RenderPipeline& pipeline,
                 const CharacterModels& models,
                 std::string_view race,
                 const App::LocalBodySession& player,
                 float seconds,
                 bool wall_ahead = false,
                 CharacterRole role = CharacterRole::Player,
                 const App::FigureAction* action = nullptr);

    [[nodiscard]] bool Shown() const {
        return m_sceneOwner.Attached();
    }

private:
    void ShowOwned(entt::registry& scene,
                   Rendering::RenderPipeline& pipeline,
                   const CharacterFigure* figure,
                   std::shared_ptr<const CharacterFigure> owner,
                   const std::shared_ptr<const Rendering::BodyViewFrame>& host,
                   const App::FigureMotion& motion,
                   float seconds);

    App::SceneSkeletonOwner m_sceneOwner;
    // Which session the cached state belongs to, by its instance number: an address can be
    // reused by the next session, the number cannot.
    std::uint64_t m_session = 0;
    std::optional<App::BodyConnection> m_connection;
    const CharacterFigure* m_figure = nullptr;
    App::FigurePlay m_play;
    luminumbra::animation::Pose m_pose;
    std::optional<glm::dvec3> m_hand;
};

} // namespace Luminumbra::Client
