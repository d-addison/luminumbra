#include "PlayerStandIns.h"

#include "BoxFigure.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/world/Residents.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <numbers>

#include <glm/geometric.hpp>
#include <glm/gtc/matrix_transform.hpp>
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
    m_skeleton = std::make_shared<const anim::Skeleton>(anim::BuildSkeleton(loaded));
    m_mesh = path.string();
    return true;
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
    stand.flat =
        state.posture == 2 || state.medium == static_cast<std::uint8_t>(body::SurfaceMode::Swim);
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
    if (!ready()) {
        Forget();
        return;
    }
    // Retire the old scene before allocating any new ids. Even equal ticks in different
    // worlds begin a fresh interpolation interval and animation clock.
    std::erase_if(m_players,
                  [&](const Player& player) { return !player.entity.Matches(scene, player.key); });
    for (auto& player : m_players)
        player.seen = false;
    for (const auto& entry : roster.entries()) {
        const auto& state = entry.ledger.state();
        if (state.key.kind != body::BodyKind::Avatar || (own && state.key == *own))
            continue;
        const PlayerFigure* figure = m_figures ? m_figures->FigureFor(state.key) : nullptr;
        Show(scene, state.key, Read(state, arms), figure, seconds, tick_seconds);
    }
    Retire();
}

void PlayerStandIns::UpdateResidents(entt::registry& scene,
                                     std::span<const world::Resident> people,
                                     std::uint64_t tick,
                                     float seconds,
                                     float tick_seconds,
                                     const ResidentFigure& resolve) {
    std::erase_if(m_players,
                  [&](const Player& player) { return !player.entity.Matches(scene, player.key); });
    for (auto& player : m_players)
        player.seen = false;
    for (const auto& person : people) {
        Stand stand;
        stand.tick = tick;
        const auto& p = person.position_mm;
        stand.feet = glm::vec3(p[0], p[1], p[2]) / 1000.0f;
        const float yaw = glm::radians(static_cast<float>(person.yaw) / 256.0f);
        stand.turn = glm::angleAxis(yaw, glm::vec3(0, 1, 0));
        Show(scene, person.Key(), stand, resolve(person.pack), seconds, tick_seconds);
    }
    Retire();
}

void PlayerStandIns::Show(entt::registry& scene,
                          const body::BodyKey& key,
                          const Stand& stand,
                          const PlayerFigure* figure,
                          float seconds,
                          float tick_seconds) {
    if (!figure && m_mesh.empty())
        return;
    auto found = std::ranges::find(m_players, key, &Player::key);
    if (found == m_players.end()) {
        auto& player = m_players.emplace_back();
        player.key = key;
        player.before = player.now = stand;
        player.entity.Create(scene, player.key);
        Dress(scene, player, figure);
        found = std::prev(m_players.end());
    } else {
        if (found->now.tick != stand.tick) {
            found->before = found->now;
            found->now = stand;
            if (glm::distance(found->before.feet, stand.feet) > kTeleport)
                found->before = stand;
            found->since_tick = 0.0f;
        }
        const auto& bound = scene.get<anim::AnimationPlayerComponent>(found->entity.Get());
        if (bound.skeleton_owner != (figure ? figure->SkeletonOwner() : m_skeleton))
            Dress(scene, *found, figure);
    }
    found->seen = true;
    Draw(scene, *found, figure, (std::max)(0.0f, seconds), tick_seconds);
}

void PlayerStandIns::Retire() {
    std::erase_if(m_players, [](const Player& player) { return !player.seen; });
    for (auto& player : m_players)
        player.seen = false;
}

void PlayerStandIns::Dress(entt::registry& scene,
                           Player& player,
                           const PlayerFigure* figure) const {
    auto& mesh = scene.get<Components::SkinnedMeshComponent>(player.entity.Get());
    mesh.meshPath = figure ? figure->mesh() : m_mesh;
    mesh.textureSet = figure ? figure->textureSet() : 0;
    auto& animation = scene.get<anim::AnimationPlayerComponent>(player.entity.Get());
    animation.BindSkeleton(figure ? figure->SkeletonOwner() : m_skeleton);
    player.play = {};
}

std::optional<FigureTorso> PlayerStandIns::TorsoOf(const entt::registry& scene,
                                                   const Player& player) const {
    if (!player.entity.Matches(scene, player.key))
        return std::nullopt;
    const auto* figure = m_figures ? m_figures->FigureFor(player.key) : nullptr;
    const auto* transform = scene.try_get<Components::TransformComponent>(player.entity.Get());
    const auto* animation = scene.try_get<anim::AnimationPlayerComponent>(player.entity.Get());
    const auto& expected = figure ? figure->SkeletonOwner() : m_skeleton;
    if (!transform || !animation || !expected || animation->skeleton_owner != expected)
        return std::nullopt;
    const auto rigid =
        glm::translate(glm::mat4(1.0f), transform->position) * glm::mat4_cast(transform->rotation);
    if (figure) {
        const auto model = rigid * glm::scale(glm::mat4(1.0f), transform->scale);
        return figure->Torso(model, animation->palette, player.now.crouched, player.now.flat);
    }
    // The box has one rigid trunk from the belt up. Lower the mount heights on crouch instead
    // of passing the box's non-uniform Y scale into worn gear so angled parts never shear.
    FigureTorso box{rigid, animation->palette};
    box.pelvis.joint = box.spine.joint = kChest;
    if (!player.now.flat && player.now.crouched) {
        box.pelvis.bind.y *= 0.72f;
        box.spine.bind.y *= 0.72f;
    }
    return box;
}

void PlayerStandIns::Draw(entt::registry& scene,
                          Player& player,
                          const PlayerFigure* figure,
                          float seconds,
                          float tick_seconds) const {
    const float share =
        tick_seconds > 0.0f ? (std::min)(player.since_tick / tick_seconds, 1.0f) : 1.0f;
    player.since_tick = (std::min)(player.since_tick + seconds, 2.0f * tick_seconds);

    const auto& now = player.now;
    auto step = now.feet - player.before.feet;
    auto& transform = scene.get<Components::TransformComponent>(player.entity.Get());
    transform.position = player.before.feet + step * share;
    transform.rotation = glm::slerp(player.before.turn, now.turn, share);
    const bool crouched = !now.flat && now.crouched;
    transform.scale =
        figure ? glm::vec3(figure->scale()) : glm::vec3(1.0f, crouched ? 0.72f : 1.0f, 1.0f);
    // A model lies down in its own clips; the box figure is laid on its front.
    if (now.flat && !figure) {
        // The figure lies face down along the way it looks, with its middle over the feet.
        transform.position += transform.rotation * glm::vec3(0.0f, 0.15f, -0.5f * kHeight);
        transform.rotation = transform.rotation * glm::angleAxis(0.5f * kPi, glm::vec3(1, 0, 0));
    }
    scene.patch<Components::TransformComponent>(player.entity.Get());

    step.y = 0.0f;
    const auto ticks = now.tick > player.before.tick ? now.tick - player.before.tick : 1;
    const float elapsed = static_cast<float>(ticks) * tick_seconds;
    const float speed = elapsed > 0.0f ? glm::length(step) / elapsed : 0.0f;
    // Once no tick comes any more, the figure stands still.
    const bool moving = speed > 0.05f && player.since_tick < 2.0f * tick_seconds;
    if (figure) {
        FigureMotion motion;
        motion.speed = moving ? speed : 0.0f;
        motion.crouched = now.crouched;
        motion.lying = now.flat;
        motion.holding = now.holding;
        motion.wall_ahead = m_wall && m_wall(player.key,
                                             transform.position,
                                             transform.rotation,
                                             now.flat ? 2u : (now.crouched ? 1u : 0u));
        motion.pitch = now.pitch;
        scene.get<Components::SkinnedMeshComponent>(player.entity.Get()).textureSet =
            figure->textureSet();
        auto& model = scene.get<anim::AnimationPlayerComponent>(player.entity.Get());
        figure->Pose(motion, seconds, player.play, model.pose);
        anim::ComputeJointPalette(figure->skeleton(), model.pose, model.palette);
        return;
    }
    player.stride =
        moving ? std::fmod(player.stride + speed * seconds / kStep * kPi, 2.0f * kPi) : 0.0f;
    const float swing = std::sin(player.stride) * kFullSwing * std::min(speed / kSwingSpeed, 1.0f);

    auto& box = scene.get<anim::AnimationPlayerComponent>(player.entity.Get());
    box.pose = anim::MakeBindPose(*box.skeleton);
    Pitch(box.pose, kHead, now.flat ? -0.4f * kPi : -now.pitch);
    Pitch(box.pose, kLegA, swing);
    Pitch(box.pose, kLegB, -swing);
    Pitch(box.pose, kArmA, player.gesture_left > 0.0f ? GestureOf(player) : -swing);
    Pitch(box.pose, kArmB, now.arm.value_or(swing));
    player.gesture_left = std::max(0.0f, player.gesture_left - seconds);
    anim::ComputeJointPalette(*box.skeleton, box.pose, box.palette);
}

} // namespace Luminumbra::Client::App
