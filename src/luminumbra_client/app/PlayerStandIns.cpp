#include "PlayerStandIns.h"

#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/components/CoreComponents.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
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
struct Bind {
    const char* name;
    int parent;
    glm::vec3 at; // in the figure, feet at the origin, looking along +z
};
const std::array<Bind, kJoints> kBind{{{"stand_in_base", -1, {0, 0, 0}},
                                       {"stand_in_chest", kBase, {0, .92f, 0}},
                                       {"stand_in_head", kChest, {0, 1.56f, 0}},
                                       {"stand_in_arm_a", kChest, {.25f, 1.45f, 0}},
                                       {"stand_in_arm_b", kChest, {-.25f, 1.45f, 0}},
                                       {"stand_in_leg_a", kBase, {.1f, .92f, 0}},
                                       {"stand_in_leg_b", kBase, {-.1f, .92f, 0}}}};
struct Part {
    glm::vec3 low;
    glm::vec3 high;
    Joint joint;
};
const std::array<Part, 9> kParts{{{{-.19f, .9f, -.11f}, {.19f, 1.52f, .11f}, kChest},
                                  {{-.09f, 1.56f, -.1f}, {.09f, kHeight, .1f}, kHead},
                                  // The face, so that one sees where a player looks.
                                  {{-.03f, 1.64f, .1f}, {.03f, 1.7f, .14f}, kHead},
                                  {{.2f, .84f, -.05f}, {.3f, 1.5f, .05f}, kArmA},
                                  {{-.3f, .84f, -.05f}, {-.2f, 1.5f, .05f}, kArmB},
                                  {{.03f, .08f, -.07f}, {.17f, .92f, .07f}, kLegA},
                                  {{-.17f, .08f, -.07f}, {-.03f, .92f, .07f}, kLegB},
                                  {{.04f, 0, -.09f}, {.16f, .08f, .17f}, kLegA},
                                  {{-.16f, 0, -.09f}, {-.04f, .08f, .17f}, kLegB}}};

void AddBox(const Part& part,
            std::vector<anim::SkinnedVertexData>& vertices,
            std::vector<std::uint32_t>& indices) {
    const auto center = (part.low + part.high) * 0.5f;
    const auto half = (part.high - part.low) * 0.5f;
    for (int face = 0; face < 6; ++face) {
        const int axis = face / 2;
        const float sign = face % 2 ? -1.0f : 1.0f;
        glm::vec3 normal(0.0f), u(0.0f), v(0.0f);
        normal[axis] = sign;
        u[(axis + 1) % 3] = sign;
        v[(axis + 2) % 3] = 1.0f;
        const auto base = static_cast<std::uint32_t>(vertices.size());
        for (const auto& corner : {glm::vec2(-1, -1), {1, -1}, {1, 1}, {-1, 1}}) {
            const auto at = center + half * (normal + u * corner.x + v * corner.y);
            anim::SkinnedVertexData vertex{};
            for (int i = 0; i < 3; ++i) {
                vertex.pos[i] = at[i];
                vertex.norm[i] = normal[i];
            }
            vertex.uv[0] = corner.x * 0.5f + 0.5f;
            vertex.uv[1] = corner.y * 0.5f + 0.5f;
            vertex.joints[0] = part.joint;
            vertex.weights[0] = 255;
            vertices.push_back(vertex);
        }
        for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
            indices.push_back(base + i);
    }
}

template<class T>
void Put(std::ostream& out, const std::vector<T>& values) {
    out.write(reinterpret_cast<const char*>(values.data()),
              static_cast<std::streamsize>(values.size() * sizeof(T)));
}

bool WriteFigure(const std::filesystem::path& path) {
    std::vector<anim::SkinnedVertexData> vertices;
    std::vector<std::uint32_t> indices;
    for (const auto& part : kParts)
        AddBox(part, vertices, indices);
    std::vector<anim::Lms2Joint> joints(kBind.size());
    for (std::size_t i = 0; i < joints.size(); ++i) {
        const auto& bind = kBind[i];
        const auto parent =
            bind.parent < 0 ? glm::vec3(0.0f) : kBind[static_cast<std::size_t>(bind.parent)].at;
        joints[i].nameHash = anim::HashJointName(bind.name);
        joints[i].parentIndex = bind.parent;
        for (int axis = 0; axis < 3; ++axis) {
            joints[i].localTranslation[axis] = bind.at[axis] - parent[axis];
            joints[i].inverseBind[12 + axis] = -bind.at[axis];
        }
    }
    anim::Lms2Header header{};
    header.vertexCount = static_cast<std::uint32_t>(vertices.size());
    header.indexCount = static_cast<std::uint32_t>(indices.size());
    header.jointCount = static_cast<std::uint32_t>(joints.size());
    // Room for a swung leg and arm.
    header.boundingSphere[1] = kHeight * 0.5f;
    header.boundingSphere[3] = 1.2f;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    Put(out, vertices);
    Put(out, indices);
    Put(out, joints);
    out.flush();
    return static_cast<bool>(out);
}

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

} // namespace

bool PlayerStandIns::Prepare(const std::filesystem::path& directory, std::string& error) {
    const auto path = directory / "player_stand_in.lmesh";
    anim::SkinnedMeshAsset loaded;
    if (directory.empty() || !WriteFigure(path) ||
        !anim::LoadSkinnedMeshAsset(path.string(), loaded)) {
        error = "The figure for other players could not be written.";
        return false;
    }
    m_skeleton = anim::BuildSkeleton(loaded);
    m_mesh = path.string();
    return true;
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
    if (arms)
        stand.arm = ArmOf(state, *arms);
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
    for (const auto& entry : roster.entries()) {
        const auto& state = entry.ledger.state();
        if (state.key.kind != body::BodyKind::Avatar || (own && state.key == *own))
            continue;
        auto found = std::find_if(m_players.begin(), m_players.end(), [&](const Player& player) {
            return player.key == state.key;
        });
        if (found == m_players.end()) {
            Player player;
            player.key = state.key;
            player.before = player.now = Read(state, arms);
            player.entity = scene.create();
            scene.emplace<Components::TransformComponent>(player.entity);
            scene.emplace<Components::SkinnedMeshComponent>(player.entity).meshPath = m_mesh;
            scene.emplace<anim::AnimationPlayerComponent>(player.entity).skeleton = &m_skeleton;
            m_players.push_back(player);
            found = std::prev(m_players.end());
        } else if (found->now.tick != state.tick) {
            found->before = found->now;
            found->now = Read(state, arms);
            if (glm::distance(found->before.feet, found->now.feet) > kTeleport)
                found->before = found->now;
            found->since_tick = 0.0f;
        }
        found->seen = true;
        Draw(scene, *found, std::max(0.0f, seconds), tick_seconds);
    }
    std::erase_if(m_players, [&](const Player& player) {
        if (!player.seen)
            scene.destroy(player.entity);
        return !player.seen;
    });
}

void PlayerStandIns::Draw(entt::registry& scene,
                          Player& player,
                          float seconds,
                          float tick_seconds) const {
    const float share =
        tick_seconds > 0.0f ? std::min(player.since_tick / tick_seconds, 1.0f) : 1.0f;
    player.since_tick = std::min(player.since_tick + seconds, 2.0f * tick_seconds);

    const auto& now = player.now;
    auto step = now.feet - player.before.feet;
    auto& transform = scene.get<Components::TransformComponent>(player.entity);
    transform.position = player.before.feet + step * share;
    transform.rotation = glm::slerp(player.before.turn, now.turn, share);
    transform.scale = glm::vec3(1.0f, now.crouched ? 0.72f : 1.0f, 1.0f);
    if (now.flat) {
        // The figure lies face down along the way it looks, with its middle over the feet.
        transform.position += transform.rotation * glm::vec3(0.0f, 0.15f, -0.5f * kHeight);
        transform.rotation = transform.rotation * glm::angleAxis(0.5f * kPi, glm::vec3(1, 0, 0));
    }

    step.y = 0.0f;
    const float speed = tick_seconds > 0.0f ? glm::length(step) / tick_seconds : 0.0f;
    // Once no tick comes any more, the figure stands still.
    const bool moving = speed > 0.05f && player.since_tick < 2.0f * tick_seconds;
    player.stride =
        moving ? std::fmod(player.stride + speed * seconds / kStep * kPi, 2.0f * kPi) : 0.0f;
    const float swing = std::sin(player.stride) * kFullSwing * std::min(speed / kSwingSpeed, 1.0f);

    auto& figure = scene.get<anim::AnimationPlayerComponent>(player.entity);
    figure.pose = anim::MakeBindPose(m_skeleton);
    Pitch(figure.pose, kHead, now.flat ? -0.4f * kPi : -now.pitch);
    Pitch(figure.pose, kLegA, swing);
    Pitch(figure.pose, kLegB, -swing);
    Pitch(figure.pose, kArmA, -swing);
    Pitch(figure.pose, kArmB, now.arm.value_or(swing));
    anim::ComputeJointPalette(m_skeleton, figure.pose, figure.palette);
}

} // namespace Luminumbra::Client::App
