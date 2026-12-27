#include "PlayerStandIns.h"

#include "BoxFigure.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/components/CoreComponents.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <numbers>

#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>

namespace Luminumbra::Client::App {
namespace {
namespace anim = luminumbra::animation;
namespace body = luminumbra::body;

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kStep = 0.8f;      // metres for half a stride
constexpr float kTeleport = 3.0f;  // metres in one tick that nobody walks
constexpr float kFullSwing = 0.6f; // radians
constexpr float kSwingSpeed = 3.0f;
constexpr float kHeight = 1.82f;
constexpr float kGestureSeconds = 0.4f;

enum Joint : std::uint8_t {
    kBase,
    kChest,
    kHead,
    kArmA,
    kArmB,
    kLegA,
    kLegB,
    kJoints
};
const std::array<BoxFigure::Joint, kJoints> kBind{{{"stand_in_base", -1, {0, 0, 0}},
                                                   {"stand_in_chest", kBase, {0, .92f, 0}},
                                                   {"stand_in_head", kChest, {0, 1.56f, 0}},
                                                   {"stand_in_arm_a", kChest, {.25f, 1.45f, 0}},
                                                   {"stand_in_arm_b", kChest, {-.25f, 1.45f, 0}},
                                                   {"stand_in_leg_a", kBase, {.1f, .92f, 0}},
                                                   {"stand_in_leg_b", kBase, {-.1f, .92f, 0}}}};
const auto kParts =
    std::to_array<BoxFigure::Box>({{{-.19f, .9f, -.11f}, {.19f, 1.52f, .11f}, kChest},
                                   {{-.09f, 1.56f, -.1f}, {.09f, kHeight, .1f}, kHead},
                                   // The face, so that one sees where a player looks.
                                   {{-.03f, 1.64f, .1f}, {.03f, 1.7f, .14f}, kHead},
                                   {{.2f, .84f, -.05f}, {.3f, 1.5f, .05f}, kArmA},
                                   {{-.3f, .84f, -.05f}, {-.2f, 1.5f, .05f}, kArmB},
                                   {{.03f, .08f, -.07f}, {.17f, .92f, .07f}, kLegA},
                                   {{-.17f, .08f, -.07f}, {-.03f, .92f, .07f}, kLegB},
                                   {{.04f, 0, -.09f}, {.16f, .08f, .17f}, kLegA},
                                   {{-.16f, 0, -.09f}, {-.04f, .08f, .17f}, kLegB}});

void Pitch(anim::Pose& pose, Joint joint, float radians) {
    auto& rotation = pose.joints[joint].rotation;
    rotation[0] = std::sin(radians * 0.5f);
    rotation[3] = std::cos(radians * 0.5f);
}

// Raised to hold or guard, drawn back and brought down for a strike. Empty for an idle arm.
std::optional<float> ArmOf(const body::BodyState& state, const body::BodyProfile& profile) {
    body::HandState hands;
    body::MeleeState melee;
    if (!profile.find("hands") || !profile.find("melee") ||
        !body::BodyHands::Read(profile, state, hands) || !body::ReadMelee(profile, state, melee))
        return std::nullopt;
    const auto share = [&](int whole) {
        return whole > 0
                   ? std::min(static_cast<float>(melee.elapsed) / static_cast<float>(whole), 1.0f)
                   : 1.0f;
    };
    constexpr float kHold = -0.35f * kPi;
    constexpr float kDrawn = -0.9f * kPi;
    const float rest = hands.object.valid() ? kHold : 0.0f;
    if (melee.phase == body::MeleePhase::Windup)
        return std::lerp(rest, kDrawn, share(melee.windup));
    if (melee.phase == body::MeleePhase::Release)
        return std::lerp(kDrawn, -0.2f * kPi, share(melee.release));
    if (melee.phase == body::MeleePhase::Recovery)
        return std::lerp(-0.2f * kPi, rest, share(melee.recovery));
    if (melee.guard)
        return -0.6f * kPi;
    if (hands.charge)
        return kDrawn;
    if (hands.object.valid())
        return kHold;
    return std::nullopt;
}

bool HoldsObject(const body::BodyState& state, const body::BodyProfile& profile) {
    body::HandState hands;
    return profile.find("hands") && body::BodyHands::Read(profile, state, hands) &&
           hands.object.valid();
}

} // namespace

bool PlayerStandIns::Prepare(const std::filesystem::path& directory, std::string& error) {
    const auto path = directory / "player_stand_in.lmesh";
    anim::SkinnedMeshAsset loaded;
    // Room for a swung leg and a raised arm.
    if (directory.empty() ||
        !BoxFigure::Write(path, kBind, kParts, {0.0f, kHeight * 0.5f, 0.0f}, 1.4f) ||
        !anim::LoadSkinnedMeshAsset(path.string(), loaded)) {
        error = "The figure for other players could not be written.";
        return false;
    }
    m_skeleton = anim::BuildSkeleton(loaded);
    m_mesh = path.string();
    return true;
}

const ActionFrame* PlayerStandIns::Action(const body::BodyKey& key) const {
    const auto found = std::ranges::find(m_players, key, &Player::key);
    return found == m_players.end() ? nullptr : found->play.Action();
}

void PlayerStandIns::Gesture(const body::BodyKey& key, bool overhead) {
    const auto found = std::ranges::find(m_players, key, &Player::key);
    if (found == m_players.end())
        return;
    found->gesture_left = kGestureSeconds;
    found->overhead = overhead;
}

float PlayerStandIns::GestureOf(const Player& player) {
    const float done = 1.0f - player.gesture_left / kGestureSeconds;
    // From above the head down to the front, or out to the front and back.
    return player.overhead ? -(0.95f - 0.7f * done) * kPi : -0.45f * kPi * std::sin(done * kPi);
}

PlayerStandIns::Stand PlayerStandIns::Read(const body::BodyState& state,
                                           const body::BodyProfile* arms) {
    Stand stand;
    stand.tick = state.tick;
    for (int axis = 0; axis < 3; ++axis)
        stand.feet[axis] =
            static_cast<float>(state.position_mm[static_cast<std::size_t>(axis)]) / 1000.0f;
    stand.turn =
        glm::angleAxis(glm::radians(static_cast<float>(state.yaw) / 256.0f), glm::vec3(0, 1, 0));
    stand.pitch = glm::radians(static_cast<float>(state.pitch) / 256.0f);
    stand.crouched = state.posture == 1;
    stand.flat = state.posture == 2 || state.medium != 0;
    if (arms) {
        stand.arm = ArmOf(state, *arms);
        stand.holding = HoldsObject(state, *arms);
    }
    return stand;
}

void PlayerStandIns::Update(entt::registry& scene,
                            const body::BodyRegistry& roster,
                            const std::optional<body::BodyKey>& own,
                            float seconds,
                            float tick_seconds,
                            const body::BodyProfile* arms) {
    if (!ready())
        return;
    for (auto& player : m_players)
        player.seen = false;
    std::size_t remaining = kActionBodyBudget - 1;
    for (const auto& entry : roster.entries()) {
        const auto& state = entry.ledger.state();
        if (state.key.kind != body::BodyKind::Avatar || (own && state.key == *own))
            continue;
        auto found = std::find_if(m_players.begin(), m_players.end(), [&](const Player& player) {
            return player.key == state.key;
        });
        const auto figure = m_figures ? m_figures->AcquireFigure(state.key) : nullptr;
        if (found == m_players.end()) {
            if (!figure && m_mesh.empty())
                continue;
            Player player;
            player.key = state.key;
            player.before = player.now = Read(state, arms);
            player.entity = scene.create();
            scene.emplace<Components::TransformComponent>(player.entity);
            scene.emplace<Components::SkinnedMeshComponent>(player.entity);
            scene.emplace<anim::AnimationPlayerComponent>(player.entity);
            Dress(scene, player, figure);
            m_players.push_back(std::move(player));
            found = std::prev(m_players.end());
        } else if (found->now.tick != state.tick) {
            found->before = found->now;
            found->now = Read(state, arms);
            if (glm::distance(found->before.feet, found->now.feet) > kTeleport)
                found->before = found->now;
            found->since_tick = 0.0f;
        }
        if (figure != found->figure) {
            if (!figure && m_mesh.empty())
                continue;
            Dress(scene, *found, figure);
        }
        found->seen = true;
        const FigureAction* action = nullptr;
        auto& play = found->play;
        play.actionSlot = false;
        if (figure && figure->SupportsActions()) {
            if (!remaining) {
                play.cursor.evicted = true;
                play.cursor.current.reset();
                play.cursor.queued.reset();
                play.cursor.closing = -1;
                play.actions.reset();
            } else {
                action = m_actions ? m_actions(state.key) : nullptr;
                const bool stopped =
                    found->now.flat ||
                    (action && (!std::isfinite(action->progress) ||
                                (action->stop != ActionStop::None &&
                                 !(action->stop == ActionStop::Cancel && action->committed))));
                const bool active = action && action->current.sequence && !stopped;
                const bool hasPendingMarkers =
                    play.cursor.current &&
                    play.cursor.delivered < play.cursor.current->markers.size();
                const bool closing =
                    hasPendingMarkers && !play.cursor.evicted && !stopped &&
                    (action ? ((!action->current.sequence ||
                                action->current.sequence > play.cursor.sequence) &&
                               std::max(play.cursor.closing, action->previousProgress) >= 0)
                            : play.cursor.closing >= 0);
                const bool fading =
                    play.actions && (play.actions->output.clip || play.actions->duration > 0);
                if (active || closing || fading) {
                    --remaining;
                    play.actionSlot = true;
                    if (!play.actions) {
                        auto& model = scene.get<anim::AnimationPlayerComponent>(found->entity);
                        figure->Prepare(play, model.pose);
                    }
                } else {
                    play.cursor.evicted = false;
                    play.cursor.current.reset();
                    play.cursor.queued.reset();
                    play.cursor.closing = -1;
                    if (play.actions) {
                        play.actions->ResetTransient();
                    }
                }
            }
        } else {
            play.actions.reset();
        }
        if (!play.actionSlot) {
            action = nullptr;
        }
        Draw(scene, *found, std::max(0.0f, seconds), tick_seconds, action);
    }
    std::erase_if(m_players, [&](const Player& player) {
        if (!player.seen)
            scene.destroy(player.entity);
        return !player.seen;
    });
    std::size_t retained = 0;
    for (const auto& player : m_players) {
        if (player.play.actions)
            ++retained;
    }
    for (auto& player : m_players) {
        if (retained <= kActionBodyBudget - 1)
            break;
        if (!player.play.actionSlot && player.play.actions) {
            player.play.actions.reset();
            --retained;
        }
    }
}

void PlayerStandIns::Dress(entt::registry& scene,
                           Player& player,
                           const std::shared_ptr<const PlayerFigure>& figure) const {
    auto& mesh = scene.get<Components::SkinnedMeshComponent>(player.entity);
    mesh.meshPath = figure ? figure->mesh() : m_mesh;
    mesh.textureSet = figure ? figure->textureSet() : 0;
    scene.get<anim::AnimationPlayerComponent>(player.entity).skeleton =
        figure ? &figure->skeleton() : &m_skeleton;
    player.figure = figure;
    player.play.ResetModel();
}

void PlayerStandIns::Draw(entt::registry& scene,
                          Player& player,
                          float seconds,
                          float tick_seconds,
                          const FigureAction* action) const {
    const float share =
        tick_seconds > 0.0f ? std::min(player.since_tick / tick_seconds, 1.0f) : 1.0f;
    player.since_tick = std::min(player.since_tick + seconds, 2.0f * tick_seconds);

    const auto& now = player.now;
    auto step = now.feet - player.before.feet;
    auto& transform = scene.get<Components::TransformComponent>(player.entity);
    transform.position = player.before.feet + step * share;
    transform.rotation = glm::slerp(player.before.turn, now.turn, share);
    const PlayerFigure* const figure = player.figure.get();
    transform.scale =
        figure ? glm::vec3(figure->scale()) : glm::vec3(1.0f, now.crouched ? 0.72f : 1.0f, 1.0f);
    // A model lies down in its own clips; the box figure is laid on its front.
    if (now.flat && !figure) {
        // The figure lies face down along the way it looks, with its middle over the feet.
        transform.position += transform.rotation * glm::vec3(0.0f, 0.15f, -0.5f * kHeight);
        transform.rotation = transform.rotation * glm::angleAxis(0.5f * kPi, glm::vec3(1, 0, 0));
    }

    step.y = 0.0f;
    const float speed = tick_seconds > 0.0f ? glm::length(step) / tick_seconds : 0.0f;
    // Once no tick comes any more, the figure stands still.
    const bool moving = speed > 0.05f && player.since_tick < 2.0f * tick_seconds;
    if (figure) {
        FigureMotion motion;
        motion.action = action;
        motion.speed = moving ? speed : 0.0f;
        motion.crouched = now.crouched;
        motion.lying = now.flat;
        motion.holding = now.holding;
        motion.wall_ahead = m_wall && m_wall(player.key,
                                             transform.position,
                                             transform.rotation,
                                             now.flat ? 2u : (now.crouched ? 1u : 0u));
        motion.pitch = now.pitch;
        scene.get<Components::SkinnedMeshComponent>(player.entity).textureSet =
            figure->textureSet();
        auto& model = scene.get<anim::AnimationPlayerComponent>(player.entity);
        figure->Pose(motion, seconds, player.play, model.pose);
        anim::ComputeJointPalette(figure->skeleton(), model.pose, model.palette);
        return;
    }
    player.stride =
        moving ? std::fmod(player.stride + speed * seconds / kStep * kPi, 2.0f * kPi) : 0.0f;
    const float swing = std::sin(player.stride) * kFullSwing * std::min(speed / kSwingSpeed, 1.0f);

    auto& box = scene.get<anim::AnimationPlayerComponent>(player.entity);
    box.pose = anim::MakeBindPose(m_skeleton);
    Pitch(box.pose, kHead, now.flat ? -0.4f * kPi : -now.pitch);
    Pitch(box.pose, kLegA, swing);
    Pitch(box.pose, kLegB, -swing);
    Pitch(box.pose, kArmA, player.gesture_left > 0.0f ? GestureOf(player) : -swing);
    Pitch(box.pose, kArmB, now.arm.value_or(swing));
    player.gesture_left = std::max(0.0f, player.gesture_left - seconds);
    anim::ComputeJointPalette(m_skeleton, box.pose, box.palette);
}

} // namespace Luminumbra::Client::App
