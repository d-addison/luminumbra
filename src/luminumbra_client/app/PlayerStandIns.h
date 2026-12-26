#pragma once

// Draws the other players of a visited world as plain figures. There is no player model yet, so
// the figure is made of boxes, like the one of the body view stage. It only reads the bodies.

#include "PlayerFigure.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/body/BodyRegistry.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <glm/gtc/quaternion.hpp>
#include <glm/vec3.hpp>

#include <entt/entity/registry.hpp>

namespace Luminumbra::Client::App {

class PlayerStandIns {
public:
    // Writes the figure into `directory`, where it must stay while figures are drawn. False
    // and `error` when that fails: then nobody is drawn.
    bool Prepare(const std::filesystem::path& directory, std::string& error);
    [[nodiscard]] bool ready() const {
        return !m_mesh.empty() || m_figures;
    }
    // Draws each player with the model `source` has for them; a player it has none for keeps
    // the box figure. The source must outlive the figures, or be replaced by null.
    void UseFigures(const PlayerFigureSource* source) {
        m_figures = source;
    }
    // Tells whether a wall is close ahead of the body `key` standing at `feet`, turned by `turn`,
    // in `posture` (0 standing, 1 crouching, 2 prone): the probe is the race's, lower and longer
    // when crouched. Only models read it.
    using WallProbe = std::function<bool(const luminumbra::body::BodyKey& key,
                                         const glm::vec3& feet,
                                         const glm::quat& turn,
                                         std::size_t posture)>;
    void UseWallProbe(WallProbe probe) {
        m_wall = std::move(probe);
    }
    using ActionSource =
        std::function<const FigureAction*(const luminumbra::body::BodyKey&)>;
    void UseActions(ActionSource source) {
        m_actions = std::move(source);
    }
    [[nodiscard]] const ActionFrame* Action(const luminumbra::body::BodyKey& key) const;

    // Shows every player in `roster` except `own`, between their last two committed ticks.
    // Call it once per frame after the ticks. With `arms`, the profile of the players, the right
    // arm shows what it holds, guards and strikes. `scene` must not be the simulated registry.
    void Update(entt::registry& scene,
                const luminumbra::body::BodyRegistry& roster,
                const std::optional<luminumbra::body::BodyKey>& own,
                float seconds,
                float tick_seconds,
                const luminumbra::body::BodyProfile* arms = nullptr);
    // Moves an arm of the player's figure once: `overhead` for a throw or a blow, otherwise
    // for work in front of it.
    void Gesture(const luminumbra::body::BodyKey& key, bool overhead);
    // The scene is gone, or about to go.
    void Forget() {
        m_players.clear();
    }
    [[nodiscard]] std::size_t size() const {
        return m_players.size();
    }

private:
    struct Stand {
        std::uint64_t tick = 0;
        glm::vec3 feet{0.0f};
        glm::quat turn{1.0f, 0.0f, 0.0f, 0.0f};
        float pitch = 0.0f; // radians, up
        bool crouched = false;
        bool flat = false;        // lying or swimming
        bool holding = false;     // something is in the hands
        std::optional<float> arm; // radians of the right arm, when it does not just walk
    };
    struct Player {
        luminumbra::body::BodyKey key;
        entt::entity entity = entt::null;
        Stand before;
        Stand now;
        float since_tick = 0.0f;   // seconds
        float gesture_left = 0.0f; // seconds
        bool overhead = false;
        float stride = 0.0f; // radians
        bool seen = false;
        std::shared_ptr<const PlayerFigure> figure; // null: the box figure
        FigurePlay play;
    };
    [[nodiscard]] static float GestureOf(const Player& player);
    static Stand Read(const luminumbra::body::BodyState& state,
                      const luminumbra::body::BodyProfile* arms);
    void Draw(entt::registry& scene, Player& player, float seconds, float tick_seconds,
              const FigureAction* action) const;

    void Dress(entt::registry& scene,
               Player& player,
               const std::shared_ptr<const PlayerFigure>& figure) const;

    const PlayerFigureSource* m_figures = nullptr;
    WallProbe m_wall;
    ActionSource m_actions;
    std::string m_mesh;
    // The animation players of the figures point at it.
    luminumbra::animation::Skeleton m_skeleton;
    std::vector<Player> m_players;
};

} // namespace Luminumbra::Client::App
