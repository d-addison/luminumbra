#pragma once

// What a model of a player has to offer, so that other players can be drawn with one instead of
// boxes. The game supplies the models; this only says how they are asked for and posed.

#include "FigureAction.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/body/BodyState.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <memory>
#include <span>
#include <string>
#include <utility>

namespace Luminumbra::Client::App {

// Authoritative connection identity for action sequences and motion history.
// Action sequences are monotonic per (key, session_epoch, control_epoch); changing
// any field starts a fresh sequence space and clears prior history.
struct BodyConnection {
    luminumbra::body::BodyKey key;
    std::uint32_t session_epoch = 0;
    std::uint32_t control_epoch = 0;

    [[nodiscard]] static constexpr BodyConnection
    Of(const luminumbra::body::BodyState& state) noexcept {
        return {state.key, state.session_epoch, state.control_epoch};
    }
    friend constexpr bool operator==(const BodyConnection&, const BodyConnection&) = default;
};

// How one player moves in one frame, read from the body.
struct FigureMotion {
    float speed = 0.0f; // metres per second along the ground
    bool crouched = false;
    bool lying = false; // prone, or swimming
    bool holding = false;
    bool wall_ahead = false; // a wall is close ahead
    float pitch = 0.0f;      // radians, where the head looks, up is positive
    const FigureAction* action = nullptr;
};

// The clips one player is blending between. The model reads and writes it; it keeps no
// player of its own.
struct FigurePlay {
    int clip = -1;
    int from = -1;          // the clip being left, while `blend` is below one
    float time = 0.0f;      // seconds into `clip`
    float from_time = 0.0f; // seconds into `from`
    float blend = 1.0f;
    std::uint8_t gait =
        0; // the walk, jog or run last shown (a Move), 0 when none: for the hysteresis
    ActionCursor cursor;
    std::unique_ptr<ActionPlayback> actions;
    bool actionSlot = true;
    void ResetModel() {
        FigurePlay fresh;
        fresh.cursor = std::move(cursor);
        fresh.actionSlot = actionSlot;
        *this = std::move(fresh);
    }
    [[nodiscard]] const ActionFrame* Action() const {
        return actionSlot && actions ? &actions->output : nullptr;
    }
};

// The skinning palette moves points from the bind mesh into the current pose. Keep the
// mounting points in that same space, independent of the axes the artist gave each bone.
struct FigureMount {
    int joint = -1;
    glm::vec3 bind{};
};

struct FigureTorso {
    glm::mat4 model{1.0f};
    std::span<const float> palette;
    FigureMount pelvis{-1, {0.0f, 0.92f, 0.0f}};
    FigureMount spine{-1, {0.0f, 1.12f, 0.0f}};

    // With no usable joints the palette cannot carry the stance. Use the box pose,
    // lowering the mounts themselves on crouch to avoid shearing angled attachments.
    static FigureTorso Rigid(const glm::mat4& root, bool crouched, bool flat) {
        FigureTorso torso;
        torso.model = root;
        if (flat) {
            torso.model = glm::rotate(glm::translate(root, glm::vec3(0.0f, 0.15f, -0.91f)),
                                      glm::radians(90.0f),
                                      glm::vec3(1, 0, 0));
        } else if (crouched) {
            torso.pelvis.bind.y *= 0.72f;
            torso.spine.bind.y *= 0.72f;
        }
        return torso;
    }
};

class PlayerFigure {
public:
    virtual ~PlayerFigure() = default;
    // Where the skinned mesh is, and the texture set it samples.
    [[nodiscard]] virtual const std::string& mesh() const = 0;
    [[nodiscard]] virtual std::int32_t textureSet() const = 0;
    [[nodiscard]] const luminumbra::animation::Skeleton& skeleton() const {
        return *m_skeleton;
    }
    [[nodiscard]] const std::shared_ptr<const luminumbra::animation::Skeleton>&
    SkeletonOwner() const {
        return m_skeleton;
    }
    // The drawn size against the model's own.
    [[nodiscard]] virtual float scale() const = 0;
    [[nodiscard]] virtual bool SupportsActions() const {
        return false;
    }
    virtual void Prepare(FigurePlay&, luminumbra::animation::Pose&) const {}
    // The pose after `seconds` more of this motion.
    virtual void Pose(const FigureMotion& motion,
                      float seconds,
                      FigurePlay& play,
                      luminumbra::animation::Pose& out) const = 0;

    [[nodiscard]] FigureTorso Torso(const glm::mat4& model,
                                    std::span<const float> palette,
                                    bool crouched = false,
                                    bool flat = false) const {
        if (m_pelvis.joint < 0 && m_spine.joint < 0)
            return FigureTorso::Rigid(model, crouched, flat);
        return {model, palette, m_pelvis, m_spine};
    }

protected:
    explicit PlayerFigure(luminumbra::animation::Skeleton rig)
        : m_skeleton(std::make_shared<const luminumbra::animation::Skeleton>(std::move(rig))) {}

    FigureMount m_pelvis = FigureTorso{}.pelvis;
    FigureMount m_spine = FigureTorso{}.spine;

private:
    std::shared_ptr<const luminumbra::animation::Skeleton> m_skeleton;
};

class PlayerFigureSource {
public:
    virtual ~PlayerFigureSource() = default;
    // Fixed sources own their figures. Reloadable sources return an owning handle.
    [[nodiscard]] virtual std::shared_ptr<const PlayerFigure>
    AcquireFigure(const luminumbra::body::BodyKey& key) const {
        return {std::shared_ptr<const PlayerFigure>{}, FigureFor(key)};
    }
    // The model to draw `key` with, or null for a box figure. The answer may change.
    [[nodiscard]] virtual const PlayerFigure*
    FigureFor(const luminumbra::body::BodyKey& key) const = 0;
};

} // namespace Luminumbra::Client::App
