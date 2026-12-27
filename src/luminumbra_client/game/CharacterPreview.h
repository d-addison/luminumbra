#pragma once

// The character page's live figure: the chosen race standing at rest in the real renderer, slowly
// turning, with a drag to turn it by hand. It is drawn as the model other players are seen as (the
// head shows), in a small scene of its own, and read back as a picture the page shows in place of
// the portrait. Without an installed model nothing here shows anything and the page keeps its
// portrait.

#include "app/PlayerFigure.h"
#include "game/CharacterModels.h"
#include "luminumbra_common/game/RaceBodies.h"

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {
class Camera;
class RenderPipeline;
} // namespace Luminumbra::Rendering
namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Client {

// The size of the picture the page shows, in pixels. The page scales it to its own box.
inline constexpr int kPreviewWidth = 384;
inline constexpr int kPreviewHeight = 512;

// Where the figure faces. It turns by itself, and a drag turns it by hand and holds the slow
// turn off for a while, so that it does not run away from the hand.
class PreviewSpin {
public:
    static constexpr float kRadiansPerSecond = 0.4f; // a round in about sixteen seconds
    static constexpr float kRestSeconds = 2.0f;      // the slow turn waits this long after a drag
    static constexpr float kRadiansPerPixel = 0.012f;

    void Advance(float seconds);
    // Pixels dragged to the right turn the front of the figure to the right of the picture.
    void Drag(float pixels);
    void Reset();
    [[nodiscard]] float yaw() const {
        return m_yaw;
    }
    [[nodiscard]] bool resting() const {
        return m_rest > 0.0f;
    }

private:
    float m_yaw = 0.0f; // radians, kept within one round
    float m_rest = 0.0f;
};

// The camera for a figure of `height_m` standing at `stand`, looking along `flat_front` (a unit
// vector on the ground plane): level, at the middle of the figure, far enough that the figure
// fills most of a picture kPreviewHeight pixels high, which is cut from the middle of a frame
// `frame_height` pixels high. The figure's own front faces the camera when `turn` is zero.
struct PreviewShot {
    glm::vec3 eye{0.0f};
    glm::vec3 target{0.0f};
    float yaw_degrees = 0.0f; // the Camera's own yaw
    float frame_fov_degrees = 45.0f;
    float crop_fov_degrees = 20.0f; // what the picture itself spans
    float facing = 0.0f;            // radians about +Y that the figure is turned for `turn` zero
};
[[nodiscard]] PreviewShot
ShootFigure(const glm::vec3& stand, const glm::vec3& flat_front, float height_m, int frame_height);
// Whether a frame is large enough to cut the picture from.
[[nodiscard]] bool PreviewFits(int frame_width, int frame_height);

class CharacterPreview {
public:
    // `models` and `races` outlive this.
    void Bind(const CharacterModels* models, const luminumbra::game::RaceBodies* races);
    // Shows `race`. A race without an installed model shows nothing (Showing() is false), and the
    // spin starts again from the front when the race changes.
    void Show(std::string_view race);
    void Hide();
    void Drag(float pixels) {
        m_spin.Drag(pixels);
    }
    void Advance(float seconds);

    [[nodiscard]] bool Showing() const {
        return m_entity != entt::null;
    }
    [[nodiscard]] const std::string& race() const {
        return m_race;
    }
    [[nodiscard]] const PreviewSpin& spin() const {
        return m_spin;
    }
    // The figure's height, from the race table, in metres.
    [[nodiscard]] float HeightMeters() const;

    // Draws the figure at `stand` of `world`, seen along `flat_front`, into the back buffer and
    // reads the picture back, kPreviewWidth x kPreviewHeight RGBA, top row first. False when
    // nothing is shown or the frame is too small, with the old picture kept.
    bool Draw(Rendering::RenderPipeline& pipeline,
              Systems::SHIELD_WorldSystem& world,
              const glm::vec3& stand,
              const glm::vec3& flat_front,
              float seconds,
              int frame_width,
              int frame_height);
    [[nodiscard]] const std::vector<unsigned char>& pixels() const {
        return m_pixels;
    }

    // The figure's place and pose as set for the next draw, for the tests.
    [[nodiscard]] glm::quat Rotation(const glm::vec3& flat_front) const;
    [[nodiscard]] const entt::registry& scene() const {
        return m_scene;
    }

private:
    const CharacterFigure* Select(std::string_view race);
    bool Place(const glm::vec3& stand, const glm::vec3& flat_front, float seconds);

    const CharacterModels* m_models = nullptr;
    const luminumbra::game::RaceBodies* m_races = nullptr;
    std::string m_race;
    std::shared_ptr<const CharacterFigure> m_figure;
    entt::registry m_scene;
    entt::entity m_entity = entt::null;
    App::FigurePlay m_play;
    PreviewSpin m_spin;
    std::vector<unsigned char> m_pixels;
};

} // namespace Luminumbra::Client
