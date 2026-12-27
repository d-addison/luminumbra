#pragma once

// Interpolates committed poses into skinned characters, with a box figure for missing art.
// Use a separate instance for each scene and roster.

#include "FigureEntity.h"
#include "PlayerFigure.h"
#include "SceneSkeletonOwner.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/body/BodyRegistry.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glm/gtc/quaternion.hpp>
#include <glm/vec3.hpp>

#include <entt/entity/registry.hpp>

namespace Luminumbra::world {
struct Resident;
}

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
        if (source == m_figures)
            return;
        Forget();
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
    using ResidentFigure = std::function<const PlayerFigure*(std::string_view pack)>;
    void UpdateResidents(entt::registry& scene,
                         std::span<const world::Resident> people,
                         std::uint64_t tick,
                         float seconds,
                         float tick_seconds,
                         const ResidentFigure& resolve);
    // Read the same interpolated model and palette the scene will draw, until the next Update.
    template<typename Visit>
    void ForEachTorso(const entt::registry& scene, Visit visit) const {
        for (const auto& player : m_players)
            if (const auto torso = TorsoOf(scene, player))
                visit(player.key, *torso);
    }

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
        BodyConnection connection;
        SceneSkeletonOwner binding;
        Stand before;
        Stand now;
        float since_tick = 0.0f;   // seconds
        float gesture_left = 0.0f; // seconds
        bool overhead = false;
        float stride = 0.0f; // radians
        bool seen = false;
        FigurePlay play;
    };
    [[nodiscard]] static float GestureOf(const Player& player);
    [[nodiscard]] std::optional<FigureTorso> TorsoOf(const entt::registry& scene,
                                                     const Player& player) const;
    static Stand Read(const luminumbra::body::BodyState& state,
                      const luminumbra::body::BodyProfile* arms);
    void Show(entt::registry& scene,
              const luminumbra::body::BodyKey& key,
              const BodyConnection& connection,
              const Stand& stand,
              const std::shared_ptr<const PlayerFigure>& figure,
              float seconds,
              float tick_seconds,
              std::size_t* remaining_actions = nullptr);
    void Retire();
    void Draw(entt::registry& scene,
              Player& player,
              float seconds,
              float tick_seconds,
              const FigureAction* action) const;

    void Dress(entt::registry& scene,
               Player& player,
               const std::shared_ptr<const PlayerFigure>& figure) const;

    const PlayerFigureSource* m_figures = nullptr;
    WallProbe m_wall;
    ActionSource m_actions;
    std::string m_mesh;
    std::shared_ptr<const luminumbra::animation::Skeleton> m_skeleton;
    std::vector<Player> m_players;
};

} // namespace Luminumbra::Client::App
