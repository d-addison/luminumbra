#pragma once

// The player's own body in the first person view, drawn from an installed character model: arms,
// torso and legs of the same model other players see, with the triangles of the head left out of
// the view the player looks from. The model carries what the hand holds at its hand socket.
// Without an installed model the host still provides a frame for worn equipment.

#include "app/FigureEntity.h"
#include "app/PlayerFigure.h"
#include "game/CharacterModels.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/game/RaceBodies.h"

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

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

    // As in Dress, the live `figure` supplies the scale and mounts when it still matches the
    // figure that produced the current skinning palette; cached raw pointers are never
    // dereferenced. Without a matching figure, use the rigid stance of the box figure.
    [[nodiscard]] App::FigureTorso Torso(const glm::mat4& root,
                                         const luminumbra::body::BodyState& state,
                                         const CharacterFigure* figure = nullptr) const {
        if (figure && figure == m_figure &&
            m_palette.size() == 16u * figure->skeleton().joints.size())
            return figure->Torso(glm::scale(root, glm::vec3(figure->scale())),
                                 m_palette,
                                 state.posture == 1,
                                 Flat(state));
        return FallbackTorso(root, state);
    }

    // Scene-checked overload: also requires the dressed entity to still belong to `scene` so a
    // world swap without Hide() cannot reuse a prior world's pose palette.
    [[nodiscard]] App::FigureTorso Torso(const entt::registry& scene,
                                         const glm::mat4& root,
                                         const luminumbra::body::BodyState& state,
                                         const CharacterFigure* figure) const {
        if (figure && figure == m_figure && ShownIn(scene, state.key) &&
            m_palette.size() == 16u * figure->skeleton().joints.size())
            return figure->Torso(glm::scale(root, glm::vec3(figure->scale())),
                                 m_palette,
                                 state.posture == 1,
                                 Flat(state));
        return FallbackTorso(root, state);
    }

    // Draws it: makes the entity the renderer draws the body on and selects the dressed view.
    // With nothing to draw it takes the body away again.
    void Show(entt::registry& scene,
              Rendering::RenderPipeline& pipeline,
              const CharacterFigure* figure,
              const std::shared_ptr<const Rendering::BodyViewFrame>& host,
              const App::FigureMotion& motion,
              float seconds,
              const luminumbra::body::BodyKey& key);
    void Hide(entt::registry& scene, Rendering::RenderPipeline& pipeline);
    // Clears local body state and unselects the view when the previous scene is already gone.
    void Forget(Rendering::RenderPipeline& pipeline);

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
                 CharacterRole role = CharacterRole::Player);

    [[nodiscard]] bool Shown() const {
        return m_entity.Get() != entt::null;
    }
    [[nodiscard]] bool ShownIn(const entt::registry& scene) const {
        return ShownIn(scene, m_key);
    }
    [[nodiscard]] bool ShownIn(const entt::registry& scene,
                               const luminumbra::body::BodyKey& key) const {
        return m_entity.Matches(scene, key);
    }

private:
    static bool Flat(const luminumbra::body::BodyState& state) {
        return state.posture == 2 ||
               state.medium == static_cast<std::uint8_t>(luminumbra::body::SurfaceMode::Swim);
    }
    static App::FigureTorso FallbackTorso(const glm::mat4& root,
                                          const luminumbra::body::BodyState& state) {
        return App::FigureTorso::Rigid(root, state.posture == 1, Flat(state));
    }

    App::FigureEntity m_entity;
    luminumbra::body::BodyKey m_key;
    const CharacterFigure* m_figure = nullptr;
    App::FigurePlay m_play;
    luminumbra::animation::Pose m_pose;
    std::vector<float> m_palette;
    std::optional<glm::dvec3> m_hand;
};

} // namespace Luminumbra::Client
