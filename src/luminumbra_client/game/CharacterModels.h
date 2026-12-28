#pragma once

// The character models installed on this machine, and the figures drawn from them. A model is
// a published body kit (mesh, clips and the rig companion it is bound by) with its textures,
// described by a character pack. Nothing here is required: without an installed pack every
// player keeps the stand-in figure.

#include "app/PlayerFigure.h"
#include "game/CharacterMotion.h"
#include "game/CharacterPack.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/game/RaceBodies.h"

#include <algorithm>
#include <glm/glm.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace luminumbra::body {
struct RigCompanion;
}

namespace Luminumbra::Client {

// One race's model in one role, ready to pose.
class CharacterFigure final : public App::PlayerFigure {
public:
    explicit CharacterFigure(luminumbra::animation::Skeleton rig)
        : PlayerFigure(std::move(rig)) {}

    const std::string& mesh() const override {
        return m_mesh;
    }
    std::int32_t textureSet() const override {
        return m_texture_set;
    }
    float scale() const override {
        return m_scale;
    }
    bool SupportsActions() const override {
        return m_actions != nullptr;
    }
    void Prepare(App::FigurePlay& play, luminumbra::animation::Pose& out) const override;
    void Pose(const App::FigureMotion& motion,
              float seconds,
              App::FigurePlay& play,
              luminumbra::animation::Pose& out) const override;

    [[nodiscard]] const std::string& race() const {
        return m_race;
    }
    [[nodiscard]] bool Has(Move move) const;
    [[nodiscard]] const luminumbra::animation::ActionSet* Actions() const {
        return m_actions.get();
    }
    [[nodiscard]] std::size_t clips() const {
        return m_clips.size();
    }
    // The length in seconds of the clip of a move, 0 when the kit has none.
    [[nodiscard]] float duration(Move move) const {
        const int clip = m_clip_of[static_cast<std::size_t>(move)];
        return clip < 0 ? 0.0f : m_clips[static_cast<std::size_t>(clip)].duration;
    }
    // The head's triangles that the own view hides at a detail level (0 is the full detail); the
    // last range serves any coarser level. Empty when the pack names none.
    [[nodiscard]] IndexRange HeadHidden(std::size_t level) const {
        if (m_head_hidden.empty())
            return {};
        return m_head_hidden[std::min(level, m_head_hidden.size() - 1)];
    }
    // Where the hand socket is, in the model's own space, for a pose made by Pose(). Empty when
    // the kit has no such socket.
    [[nodiscard]] std::optional<glm::mat4> HandFrame(const luminumbra::animation::Pose& pose) const;
    // The ground speeds the clips of this kit were authored at (0: it has no such clip).
    [[nodiscard]] const MoveSpeeds& speeds() const {
        return m_speeds;
    }

private:
    friend class CharacterModels;
    void LayerAction(const App::FigureMotion& motion,
                     float seconds,
                     App::FigurePlay& play,
                     luminumbra::animation::Pose& out) const;
    void ApplyLookAndResponse(const App::FigureMotion& motion,
                              App::ActionPlayback* state,
                              luminumbra::animation::Pose& out) const;
    std::shared_ptr<const luminumbra::animation::ActionSet> m_actions;
    luminumbra::animation::ActionStyle m_style = luminumbra::animation::ActionStyle::Realistic;
    std::string m_race;
    std::string m_mesh;
    std::atomic<std::int32_t> m_texture_set{0};
    float m_scale = 1.0f;
    std::vector<luminumbra::animation::AnimationClip> m_clips;
    std::array<int, static_cast<std::size_t>(Move::Count)> m_clip_of{}; // -1: none
    int m_head = -1; // skeleton joint the look pitch turns
    std::vector<IndexRange> m_head_hidden;
    int m_hand = -1;              // skeleton joint the hand socket sits on
    glm::mat4 m_hand_local{1.0f}; // the socket in that joint's space
    MoveSpeeds m_speeds;
};

class CharacterModels {
public:
    // Looks at every pack below <root>/game-assets/characters. A missing directory is no
    // problem. A pack that cannot be used is reported in `errors` and skipped. The clips follow
    // the speeds the pack states (`clip_speeds_m_s`); `races` is not read for them. Returns how
    // many figures were made.
    std::size_t Load(const std::filesystem::path& root,
                     const luminumbra::game::RaceBodies& races,
                     std::vector<std::string>& errors);
    // Loads from one pack directory. False with `errors` when it cannot be used.
    bool LoadPack(const std::filesystem::path& directory,
                  const luminumbra::game::RaceBodies& races,
                  std::vector<std::string>& errors);

    // Resolves the head joint and pelvis/spine equipment mounts for a compiled skeleton and rig
    // companion, excluding the hidden head/neck subtree and degenerate inverse-bind matrices.
    static void ResolveTorsoMounts(const luminumbra::animation::Skeleton& skeleton,
                                   const luminumbra::body::RigCompanion& companion,
                                   int& head,
                                   App::FigureMount& pelvis,
                                   App::FigureMount& spine);

    // Replace all roles of a loaded race in one publication after successful staging.
    bool ReloadPack(const std::filesystem::path& directory, std::vector<std::string>& errors);
    void Clear();
    [[nodiscard]] bool empty() const {
        return size() == 0;
    }
    [[nodiscard]] std::size_t size() const {
        std::lock_guard lock(m_mutex);
        return m_figures.size();
    }
    [[nodiscard]] std::shared_ptr<const CharacterFigure> Acquire(std::string_view race,
                                                                 CharacterRole role) const;
    // Non-owning lookup for non-reloading startup/test registries; live views use Acquire.
    [[nodiscard]] const CharacterFigure* Find(std::string_view race, CharacterRole role) const;
    // Residents name one installed directory and require its own villager role.
    [[nodiscard]] const CharacterFigure* FindResident(std::string_view pack) const;
    // The first installed selectable race of a player or visitor pack, or empty when unnamed
    // visitors keep the box.
    [[nodiscard]] std::string FirstRace() const {
        std::lock_guard lock(m_mutex);
        return m_first_selectable;
    }
    // The texture files of every figure, in the order of their sets, to append after the
    // sets already loaded: `first` is the index the first of them gets.
    struct TextureFiles {
        std::filesystem::path albedo;
        std::filesystem::path normal;
        std::filesystem::path orm;

        bool operator==(const TextureFiles&) const = default;
    };
    [[nodiscard]] std::vector<TextureFiles> textures() const {
        std::lock_guard lock(m_mutex);
        return m_textures;
    }
    void AssignTextureSets(std::int32_t first);
    // Appends the texture files after those already in `sets` and points each figure at its
    // own. `Set` is built from an albedo, a normal and an orm path.
    template<typename Set>
    void AppendTextureSets(std::vector<Set>& sets) {
        std::lock_guard lock(m_mutex);
        AssignLocked(static_cast<std::int32_t>(sets.size()));
        for (const auto& files : m_textures)
            sets.push_back(Set{files.albedo, files.normal, files.orm});
    }

private:
    bool Publish(const std::filesystem::path& directory,
                 const luminumbra::game::RaceBodies* races,
                 std::vector<std::string>& errors,
                 bool replace);
    void AssignLocked(std::int32_t first);
    struct Entry {
        std::string pack;
        std::string race;
        CharacterRole role;
        std::shared_ptr<CharacterFigure> figure;
        std::size_t texture = 0; // into m_textures
    };
    mutable std::mutex m_mutex;
    std::optional<std::int32_t> m_firstTexture;
    std::vector<Entry> m_figures;
    std::vector<TextureFiles> m_textures;
    std::string m_first_selectable;
};

// Which model each other player is drawn with: the one of the race said for them, else of
// the default race. A player with no installed model keeps the box figure.
class VisitorFigures final : public App::PlayerFigureSource {
public:
    // `models` must outlive this.
    void Use(const CharacterModels* models, std::string default_race) {
        m_models = models;
        m_default = std::move(default_race);
    }
    void SetRace(const luminumbra::body::BodyKey& key, std::string race);
    void Forget() {
        m_races.clear();
    }
    [[nodiscard]] const std::string& RaceOf(const luminumbra::body::BodyKey& key) const;
    std::shared_ptr<const App::PlayerFigure>
    AcquireFigure(const luminumbra::body::BodyKey& key) const override;
    const App::PlayerFigure* FigureFor(const luminumbra::body::BodyKey& key) const override;

private:
    const CharacterModels* m_models = nullptr;
    std::string m_default;
    std::vector<std::pair<luminumbra::body::BodyKey, std::string>> m_races;
};

} // namespace Luminumbra::Client
