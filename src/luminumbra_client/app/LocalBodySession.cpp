#include "app/LocalBodySession.h"

#include "app/DeveloperMode.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/body/BodyContinuation.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/LooseProps.h"
#include "player/CameraClearance.h"
#include "player/SaveAnchor.h"
#include "rendering/Camera.h"
#include "session/ItemInSight.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <utility>

namespace Luminumbra::Client::App {
namespace body = luminumbra::body;
namespace {

constexpr body::BodyKey kLocalPlayer{body::BodyKind::Avatar, 1, 1};
// The head sweeps through this much space around the feet, in millimetres.
constexpr std::int64_t kCoverReachMm = 1000;
constexpr std::int64_t kCoverHeightMm = 2300;
// How fast the eye follows a stance change, in metres per second.
constexpr float kStanceEyeSpeed = 4.0f;

BodyBindingConfig LocalBindings(const body::BodyProfile& profile) {
    BodyBindingConfig config;
    config.queued_edges = profile.limits.queued_edges;
    config.toggle.set(static_cast<std::size_t>(InputAction::Crouch));
    config.tap_hands = true;
    return config;
}

std::int32_t BodyYaw(float camera_yaw) {
    const auto units = static_cast<std::int32_t>(
        std::lround(std::fmod(90.0 - static_cast<double>(camera_yaw), 360.0) * 256.0));
    return (units % body::kYawUnitsPerTurn + body::kYawUnitsPerTurn) % body::kYawUnitsPerTurn;
}

// No body gets farther than this in the ticks of one frame.
bool Near(const body::BodyState& before, const body::BodyState& after) {
    constexpr std::int64_t kJumpMm = 2000;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto step = after.position_mm[axis] - before.position_mm[axis];
        if (step > kJumpMm || step < -kJumpMm)
            return false;
    }
    return true;
}

std::uint64_t NextSessionInstance() {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

LocalBodySession::LocalBodySession(world::GameSession& session,
                                   Rendering::Camera& camera,
                                   std::shared_ptr<const luminumbra::game::BipedPolicy> policy,
                                   const luminumbra::game::RaceBody& race,
                                   bool live)
    : m_instance(NextSessionInstance())
    , m_session(session)
    , m_camera(camera)
    , m_policy(std::move(policy))
    , m_race(race)
    , m_live(live) {
    // Until the player has a visible mesh, the view needs only a root and an eye. The arm has
    // no joints.
    // The race moves only the eye: the body that is simulated stays the policy's.
    auto eye = m_policy->rig.viewOrigin; // micrometres
    eye.y = static_cast<std::int64_t>(race.eye_height_mm) * 1000;
    eye.z = static_cast<std::int64_t>(race.view_forward_mm) * 1000;
    m_roles.roleIds = {"base", "eye"};
    m_roles.roleJoint = {0, 1};
    for (std::size_t i = 2; i < m_policy->rig.roles.size(); ++i) {
        m_roles.roleIds.push_back(m_policy->rig.roles[i].id);
        m_roles.roleJoint.push_back(-1);
    }
    m_skeleton.joints.resize(2);
    m_skeleton.joints[0].parentIndex = -1;
    m_skeleton.joints[1].parentIndex = 0;
    auto& at = m_skeleton.joints[1].bindPose.translation;
    at[0] = static_cast<float>(eye.x) / 1.0e6f;
    at[1] = static_cast<float>(eye.y) / 1.0e6f;
    at[2] = static_cast<float>(eye.z) / 1.0e6f;
}

const body::BodyProfile& LocalBodySession::Profile() const {
    return *m_policy->profile;
}

luminumbra::body::BodyKey LocalBodySession::PlayerKey() {
    return kLocalPlayer;
}

LocalBodySession::~LocalBodySession() {
    if (!m_live)
        return;
    m_session.SetBodyTickHooks({});
    (void)m_session.RemoveBodyParticipant(kLocalPlayer);
}

std::unique_ptr<LocalBodySession>
LocalBodySession::Create(world::GameSession& session,
                         Rendering::Camera& camera,
                         const std::optional<glm::vec3>& restored_feet,
                         Mode mode,
                         std::string& error,
                         const luminumbra::game::RaceBody& race,
                         bool allow_noclip) {
    auto policy = luminumbra::game::CompileRaceBiped(race, error);
    if (!policy)
        return {};
    std::unique_ptr<LocalBodySession> player(
        new LocalBodySession(session, camera, std::move(policy), race, mode == Mode::Live));
    if (restored_feet)
        camera.Position = Player::SavedSpawnAnchorForFeet(*restored_feet);
    body::BodyState like;
    like.yaw = BodyYaw(camera.Yaw);
    like.pitch = std::clamp(static_cast<std::int32_t>(std::lround(camera.Pitch * 256.0f)),
                            -body::kPitchMax,
                            body::kPitchMax);
    like.stamina = 10000;
    if (!player->Join(camera.Position, like, error))
        return {};
    auto* self = player.get();
    player->m_host = std::make_unique<LocalBodyHost>(
        camera,
        self->m_current,
        NoclipAccess{[self, allow_noclip] {
                         return (allow_noclip || LocalNoclipPermitted()) &&
                                !self->m_session.BodyIsDown(kLocalPlayer);
                     },
                     self->m_policy->stances.sets[0],
                     [self](const auto& pose, auto& scene, auto& work) {
                         return self->Gather(pose, scene, work);
                     },
                     [self](const auto& pose) { return self->Relocate(pose); },
                     [self](const glm::vec3& feet) {
                         const auto* physics = self->m_session.GetPhysicsSystem();
                         return physics ? physics->feet_clear_of_rocks(feet) : feet;
                     },
                     [allow_noclip] {
                         return allow_noclip || LocalProfileFlightPermitted();
                     }},
        nullptr,
        LocalBindings(player->Profile()));
    if (self->m_live)
        session.SetBodyTickHooks({.before = [self](std::uint64_t tick) { self->BeforeTick(tick); },
                                  .after = [self](std::uint64_t tick) { self->AfterTick(tick); },
                                  .reads_plants_only = true});
    return player;
}

std::unique_ptr<LocalBodySession>
LocalBodySession::CreateRemote(world::GameSession& session,
                               Rendering::Camera& camera,
                               RemoteBody& remote,
                               std::string& error,
                               const luminumbra::game::RaceBody& race) {
    const auto* entry = remote.Body();
    if (!entry) {
        error = "The player has no body in this world.";
        return {};
    }
    auto policy = luminumbra::game::CompileRaceBiped(race, error);
    if (!policy)
        return {};
    std::unique_ptr<LocalBodySession> player(
        new LocalBodySession(session, camera, std::move(policy), race, false));
    player->m_remote = &remote;
    player->m_joined = true;
    player->m_previous = player->m_current = entry->ledger.state();
    // Free flight would only move the view. The host decides where the body is.
    player->m_host = std::make_unique<LocalBodyHost>(
        camera, player->m_current, NoclipAccess{}, nullptr, LocalBindings(player->Profile()));
    player->GatherCover();
    return player;
}

bool LocalBodySession::Follow() {
    const auto* entry = m_remote ? m_remote->Body() : nullptr;
    if (!entry || entry->ledger.state().key != m_current.key)
        return false;
    const auto& state = entry->ledger.state();
    const bool renewed = state.session_epoch != m_current.session_epoch ||
                         state.control_epoch != m_current.control_epoch;
    if (state.tick != m_current.tick || renewed) {
        if (renewed)
            m_remoteEdges.clear();
        const auto dt = static_cast<float>(m_session.GetSimulationClock().fixed_dt());
        m_sinceTick = std::clamp(m_sinceTick - dt, 0.0f, dt);
        Hear(state);
        ShowRemote(state);
        // Commands count from what the host has confirmed.
        m_host->Resync(state);
        Reach(state);
        // The held controls stay in the capture until the host listens again.
        if (m_remote->Active())
            (void)m_host->Dispatch(m_current.tick + 1,
                                   [this](const auto& intent) { return SendRemote(intent); });
    }
    const auto look = m_remote->Unapplied();
    m_host->SetUnapplied(look.yaw, look.pitch);
    return true;
}

void LocalBodySession::ShowRemote(const body::BodyState& state) {
    const auto* predicted = m_remote->Predicted();
    const auto& shown = predicted ? *predicted : state;
    const bool close = state.session_epoch == m_current.session_epoch &&
                       state.control_epoch == m_current.control_epoch && Near(m_current, shown);
    m_previous = close ? m_current : shown;
    m_current = shown;
    GatherCover();
}

bool LocalBodySession::SendRemote(const body::BodyIntentV1& intent) {
    constexpr std::size_t kRememberedEdges = 64;
    body::PollInput poll;
    poll.axes = intent.axes;
    poll.pace = intent.pace;
    poll.effort = intent.effort;
    poll.held = intent.held;
    poll.look_yaw = intent.look_yaw;
    poll.look_pitch = intent.look_pitch;
    m_remote->Act(poll);
    poll.look_yaw = 0;
    poll.look_pitch = 0;
    // One at a time, to learn the number that each of them gets.
    for (auto edge : intent.edges) {
        const auto own = edge.sequence;
        // A module edge names an item or a throw by the host's own number already.
        if (edge.addressed && edge.verb_namespace != body::verbs::kModule) {
            const auto known = std::ranges::find(
                m_remoteEdges, *edge.addressed, &std::pair<std::uint32_t, std::uint32_t>::first);
            if (known == m_remoteEdges.end())
                continue;
            edge.addressed = known->second;
        }
        poll.edges.assign(1, edge);
        const auto number = m_remote->NextEdge();
        m_remote->Act(poll);
        if (m_remote->NextEdge() == number)
            continue;
        if (m_remoteEdges.size() == kRememberedEdges)
            m_remoteEdges.erase(m_remoteEdges.begin());
        m_remoteEdges.emplace_back(own, number);
    }
    return true;
}

bool LocalBodySession::Join(const glm::vec3& eye, const body::BodyState& like, std::string& error) {
    body::ContinuationPlan plan;
    plan.player = kLocalPlayer;
    plan.profile = m_policy->profile;
    const bool down = m_live && m_session.BodyIsDown(kLocalPlayer);
    plan.standing = m_policy->stances.sets[0];
    if (down) {
        body::BodyState prone;
        prone.posture = 2;
        body::BodyPosture pose;
        pose.phase = pose.goal = 2;
        body::PostureRequest request{.target = body::Stance::Prone};
        if (const auto& arms = m_policy->arms;
            arms &&
            std::ranges::any_of(m_session.GetGroundObjects().objects(), [](const auto& item) {
                return (item.second.flags & world::GroundObject::kHeld) != 0;
            })) {
            const auto& solids = arms->carry.solids;
            request.carried = {solids.shapes.data(), solids.count};
        }
        body::WorkBudget work;
        if (body::AdvancePosture(
                m_policy->stances, {1, 1}, {}, request, pose, prone, plan.standing, {}, work) !=
            body::SweepFault::None) {
            error = "Cannot fit the prone player and held item.";
            return false;
        }
    }
    plan.motion = m_policy->motion;
    plan.policy_epoch = 1;
    plan.join_epoch = 1;
    plan.spawn_yaw = like.yaw;
    plan.item_digest = body::Sha256Hex("none");
    plan.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
    body::RestoredBodies spawned;
    // A parked player never steps, so only a live one needs the ground around it.
    plan.live_scene = !m_live;
    if (m_live ? !m_session.AdmitBodySpawn(std::move(plan), eye, spawned, error)
               : !body::AdmitSpawn(plan, eye, m_session.GetSimulationTickCount(), spawned, error))
        return false;
    auto entry = std::move(spawned.roster.entries().front());
    auto state = entry.ledger.state();
    state.yaw = like.yaw;
    state.pitch = like.pitch;
    state.stamina = like.stamina;
    state.fatigue = like.fatigue;
    state.energy = like.energy;
    state.ledger = like.ledger;
    if (down) {
        const auto preset = body::MotionPreset(*m_policy->profile);
        if (!preset) {
            error = "Missing motion preset for the prone player.";
            return false;
        }
        const auto& durations = body::Tuning(*preset).stance_ticks;
        body::BipedMemory memory;
        state.stamina = 0;
        state.posture = memory.pose.goal = 2;
        memory.pose.phase = static_cast<std::uint8_t>(durations[0] + durations[1]);
        if (!body::WriteBiped(*m_policy->profile, memory, state)) {
            error = "Cannot restore the player prone.";
            return false;
        }
    }
    if (m_live && !m_joined)
        (void)m_session.RestoreHeldItem(*m_policy, state);
    entry.ledger = body::IntentLedger(state, m_policy->profile->verbs);
    if (m_live) {
        if (m_joined && !m_session.RemoveBodyParticipant(kLocalPlayer)) {
            error = "The player cannot leave the held item here.";
            return false;
        }
        m_joined = m_session.AddBodyParticipant(std::move(entry)) &&
                   m_session.ComposeBiped(kLocalPlayer, m_policy);
        if (!m_joined) {
            (void)m_session.RemoveBodyParticipant(kLocalPlayer);
            error = "The session refused the local player body.";
            return false;
        }
    }
    if (down)
        (void)m_session.SetBodyCondition(kLocalPlayer, {.down = true});
    m_previous = state;
    m_current = std::move(state);
    m_cover.count = 0;
    m_eyeDrop = 0.0f;
    m_eyeForward = -1.0f;
    m_forwardHold.Reset();
    // A jump to another place is not a landing.
    m_timeline.Clear();
    return true;
}

bool LocalBodySession::Gather(const body::SweepPose& pose,
                              body::CandidateSet& scene,
                              body::WorkBudget& work) {
    if (!m_live)
        return false;
    body::PathBox box;
    const auto& feet = pose.position_mm;
    box.min_mm = {feet[0] - kCoverReachMm, feet[1] - kCoverReachMm, feet[2] - kCoverReachMm};
    box.max_mm = {feet[0] + kCoverReachMm, feet[1] + kCoverHeightMm, feet[2] + kCoverReachMm};
    const glm::vec3 anchor = glm::vec3(feet[0], feet[1], feet[2]) / 1000.0f;
    return m_session.GatherBodyScene(box, scene, work, anchor);
}

bool LocalBodySession::Relocate(const body::SweepPose& pose) {
    auto like = m_current;
    like.yaw = pose.yaw;
    like.pitch = std::clamp(static_cast<std::int32_t>(std::lround(m_camera.Pitch * 256.0f)),
                            -body::kPitchMax,
                            body::kPitchMax);
    const auto& feet = pose.position_mm;
    std::string error;
    if (Join(Player::SavedSpawnAnchorForFeet(glm::vec3(feet[0], feet[1], feet[2]) / 1000.0f),
             like,
             error)) {
        m_host->Resync(m_current);
        return true;
    }
    LUMINUMBRA_CORE_WARN("The player body could not move: {}", error);
    return false;
}

void LocalBodySession::BeforeTick(std::uint64_t tick) {
    auto* entry = m_session.BodyRoster().Find(kLocalPlayer);
    if (!entry || entry->ledger.next_tick() != tick)
        return;
    const auto links = m_session.BodyCommandLinks();
    const auto valid = [&](const body::BodyEdge& edge) {
        return links.Valid(*entry, edge);
    };
    const auto submit = [&](const body::BodyIntentV1& intent) {
        const auto status = entry->ledger.Admit(intent, valid).status;
        return status == body::AdmitStatus::Accepted || status == body::AdmitStatus::Duplicate;
    };
    Reach(entry->ledger.state());
    if (m_host->Dispatch(tick, submit))
        return;
    // A tick ran without this host, or its command was refused. Start again from the
    // committed state. The held controls are still in the capture.
    m_host->Resync(entry->ledger.state());
    if (!m_host->Dispatch(tick, submit))
        LUMINUMBRA_CORE_WARN("The player body has no command for tick {}", tick);
}

void LocalBodySession::Reach(const body::BodyState& state) {
    const auto* feature = body::BodyHands::Select(*m_policy->profile);
    body::HandState hands;
    if (!feature || !body::BodyHands::Read(*m_policy->profile, state, hands))
        return;
    BodyHandsView view{feature->module, hands.object.valid(), hands.grab, hands.charge};
    view.object = hands.object;
    if (m_remote) {
        const auto local_for = [&](std::uint32_t remote_seq) -> std::optional<std::uint32_t> {
            if (remote_seq == 0)
                return std::nullopt;
            for (auto it = m_remoteEdges.rbegin(); it != m_remoteEdges.rend(); ++it) {
                if (it->second == remote_seq)
                    return it->first;
            }
            return std::uint32_t{0};
        };
        view.local_grab = local_for(hands.grab);
        view.local_charge = local_for(hands.charge);
    }
    m_host->SetHands(view);
    std::optional<body::BodyKey> target;
    const auto* props = m_session.Props();
    if (const auto carried = props ? props->HeldBy(kLocalPlayer.id) : std::nullopt) {
        // The grab key puts down what fills the arms.
        target = body::BodyKey{body::BodyKind::Other, carried->id, 1};
    } else if (!hands.object.valid()) {
        if (const auto item = ItemInSight(m_session, m_camera.Position, m_camera.Front))
            target = luminumbra::game::GroundItemKey(item->id);
    }
    m_host->SetTarget(target, std::nullopt);
}

void LocalBodySession::AfterTick(std::uint64_t) {
    const auto* entry = m_session.BodyRoster().Find(kLocalPlayer);
    if (entry)
        Observe(entry->ledger.state());
}

void LocalBodySession::Observe(const body::BodyState& state) {
    // A body that returned after its death is not drawn on the way there.
    const bool next = state.tick == m_current.tick + 1 && Near(m_current, state);
    m_previous = next ? m_current : state;
    m_current = state;
    Hear(state);
    GatherCover();
}

void LocalBodySession::Hear(const body::BodyState& state) {
    auto heard = m_timeline.Observe({&state, 1});
    m_sounds.play.insert(m_sounds.play.end(), heard.play.begin(), heard.play.end());
    m_sounds.fade.insert(m_sounds.fade.end(), heard.fade.begin(), heard.fade.end());
}

void LocalBodySession::GatherCover() {
    body::PathBox box;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto [low, high] =
            std::minmax(m_previous.position_mm[axis], m_current.position_mm[axis]);
        box.min_mm[axis] = low - (axis == 1 ? 0 : kCoverReachMm);
        box.max_mm[axis] = high + (axis == 1 ? kCoverHeightMm : kCoverReachMm);
    }
    body::WorkBudget work;
    // Without readable cover the view still follows the body. It only cannot retract.
    m_coverReadable = m_session.GatherBodyScene(box, m_cover, work);
    if (m_coverReadable)
        body::FinalizeCandidates(m_cover);
    if (m_cover.fault != body::SweepFault::None) {
        m_cover.fault = body::SweepFault::None;
        m_cover.count = 0;
    }
}

void LocalBodySession::Present(float seconds) {
    m_view.reset();
    m_rayOrigin.reset();
    if (!m_joined || m_host->Detached())
        return;
    // The eye sinks to the race's own height for the stance, and sits further forward the
    // further the view tips down. The camera gets there smoothly. The action ray starts at the
    // settled place at once, see RayOrigin.
    const float drop =
        static_cast<float>(luminumbra::game::StanceEyeMm(m_race, 0) -
                           luminumbra::game::StanceEyeMm(m_race, m_current.posture)) /
        1000.0f;
    const float step = std::max(0.0f, seconds) * kStanceEyeSpeed;
    m_eyeDrop += std::clamp(drop - m_eyeDrop, -step, step);

    body::BipedMemory motion;
    if (!body::ReadBiped(*m_policy->profile, m_current, motion))
        return;
    auto pose = luminumbra::animation::MakeBindPose(m_skeleton);
    pose.joints[1].translation[1] -= m_eyeDrop;
    // The level offset follows the stance like the height; what the pitch adds follows the view.
    const float pitch_deg = static_cast<float>(m_current.pitch) / 256.0f;
    const float level = luminumbra::game::ViewForwardMm(m_race, 0.0f, m_current.posture) / 1000.0f;
    m_eyeForward =
        m_eyeForward < 0.0f ? level : m_eyeForward + std::clamp(level - m_eyeForward, -step, step);
    const float forward =
        m_eyeForward +
        (luminumbra::game::ViewForwardMm(m_race, pitch_deg, m_current.posture) / 1000.0f - level);
    // The eye sits ahead of the body's axis, further than the capsule and the near plane
    // reach. A wall nearer than that is swept for from the axis, with the cover that blocks
    // the body. The camera comes in at once and goes out slowly. The action ray below is not
    // affected: it has its own wall rule and starts at the settled place.
    float cleared = 0.0f;
    if (m_coverReadable) {
        body::WorkBudget clearance;
        cleared = static_cast<float>(
            Rendering::ClearForwardMm(luminumbra::game::SettleEye(&m_race, m_current).axis,
                                      static_cast<std::int32_t>(m_current.yaw),
                                      static_cast<std::int32_t>(std::lround(forward * 1000.0f)),
                                      m_cover,
                                      clearance));
    }
    pose.joints[1].translation[2] =
        m_forwardHold.Step(forward * 1000.0f, cleared, seconds) / 1000.0f;

    const float alpha = TickShare(seconds);
    glm::vec3 behind;
    for (int axis = 0; axis < 3; ++axis) {
        const auto i = static_cast<std::size_t>(axis);
        behind[axis] =
            static_cast<float>(m_previous.position_mm[i] - m_current.position_mm[i]) / 1000.0f;
    }
    Rendering::BodyViewInput input{
        *m_policy->profile, m_policy->rig, m_roles, m_skeleton, pose, m_current, motion, 1};
    input.root_correction = behind * (1.0f - alpha);
    body::WorkBudget work;
    m_view = m_host->Present(input, m_cover, work);
    if (!m_view && m_cover.count) {
        // The eye can start inside a solid while the body is being pushed out of it.
        static const body::CandidateSet kOpen{};
        body::WorkBudget retry;
        m_view = m_host->Present(input, kOpen, retry);
    }
    // The host works out the same point from the committed body, with the same wall rule: an
    // unreadable cover leaves the eye on the body's axis.
    auto settled = luminumbra::game::SettleEye(&m_race, m_current);
    if (m_coverReadable) {
        body::WorkBudget reach;
        luminumbra::game::HoldBack(settled, m_cover, reach);
    } else {
        settled.eye = settled.axis;
    }
    m_rayOrigin = glm::vec3(static_cast<float>(settled.eye.x),
                            static_cast<float>(settled.eye.y),
                            static_cast<float>(settled.eye.z)) /
                  1000.0f;
}

float LocalBodySession::TickShare(float seconds) {
    const auto& clock = m_session.GetSimulationClock();
    if (!m_remote)
        return static_cast<float>(std::clamp(clock.accumulator() / clock.fixed_dt(), 0.0, 1.0));
    // The host's ticks arrive over a link. Only the time since the last one is known.
    const auto dt = static_cast<float>(clock.fixed_dt());
    m_sinceTick = std::min(m_sinceTick + std::max(0.0f, seconds), 2.0f * dt);
    return std::clamp(m_sinceTick / dt, 0.0f, 1.0f);
}

BodySoundUpdate LocalBodySession::TakeSounds() {
    return std::exchange(m_sounds, {});
}

} // namespace Luminumbra::Client::App
