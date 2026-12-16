// One owner per tick: the session and runner hosts.
//
// Detector BodyTickOwnership.Hosts runs mixed avatar and creature bodies through
// the real GameSession and ServerWorldRunner. Red: step the avatar pool twice in
// a host tick, let the generic pose sampler also advance a body-owned rig, skip
// the dispatch in a world with no creatures, or apply an impulse in the tick that
// produced it. Green: one rigid update and one avatar update per admitted tick,
// one motion writer and one pose writer per body, and a world that matches
// single steps across catch-up, reordered storage and a refused retry.

#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_server/ServerWorldRunner.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace body = ::luminumbra::body;
namespace anim = ::luminumbra::animation;
namespace C = ::Luminumbra::Components;
namespace W = ::Luminumbra::world;

constexpr std::uint32_t kSessionEpoch = 5;
constexpr std::uint32_t kControlEpoch = 2;
constexpr std::uint16_t kEffort = 0x3000;
constexpr std::uint64_t kTicks = 4;
constexpr std::uint64_t kFillerCount = 62; // one more than the owner cap with the roster

struct SessionMode {
    bool regional = false;
    bool host = false;
};

constexpr std::array<SessionMode, 2> kModes{{{false, false}, {true, true}}};

body::SweepShapeSet Standing() {
    body::SweepShapeSet set;
    set.count = 1;
    set.shapes[0] = {.role = 0, .index = 0, .a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    return set;
}

body::BodyKey Key(body::BodyKind kind, std::uint64_t id) {
    return {kind, id, 0};
}

body::BodyIntentV1 Command(const body::BodyKey& key, std::uint64_t tick) {
    body::BodyIntentV1 command;
    command.session_epoch = kSessionEpoch;
    command.key = key;
    command.control_epoch = kControlEpoch;
    command.tick = tick;
    command.command_sequence = static_cast<std::uint32_t>(tick);
    command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = body::kAxisMax;
    command.pace = 65535;
    command.effort = kEffort;
    return command;
}

std::array<std::int64_t, 3> Millimetres(const glm::vec3& metres) {
    return {static_cast<std::int64_t>(std::llround(static_cast<double>(metres.x) * 1000.0)),
            static_cast<std::int64_t>(std::llround(static_cast<double>(metres.y) * 1000.0)),
            static_cast<std::int64_t>(std::llround(static_cast<double>(metres.z) * 1000.0))};
}

body::BodyEntry MakeEntry(const body::BodyKey& key,
                          const glm::vec3& feet,
                          std::uint64_t first_tick,
                          std::uint64_t ticks,
                          std::uint32_t slot = body::kNoHostSlot) {
    body::BodyState state;
    state.key = key;
    state.session_epoch = kSessionEpoch;
    state.control_epoch = kControlEpoch;
    state.tick = first_tick - 1;
    state.position_mm = Millimetres(feet);
    state.stamina = 60000;
    state.energy = 1000;
    body::BodyEntry entry(state, Standing());
    entry.host_slot = slot;
    for (std::uint64_t tick = first_tick; tick < first_tick + ticks; ++tick) {
        EXPECT_EQ(entry.ledger.Admit(Command(key, tick)).status, body::AdmitStatus::Accepted);
    }
    return entry;
}

// A session with a transient world, a pose rig and a fixed cast:
//   avatar bodies 10 and 20 (frozen slots), creature body 5 (an entity with a
//   motor and a rig), a legacy avatar and a legacy creature that stay unowned.
class Rig {
public:
    Rig(SessionMode mode, bool with_creatures)
        : session_(mode.host ? std::make_unique<W::GameSession>(
                                   W::GameSession::AuthorityProfileOptions{
                                       .regional_water = true, .simulation_host_integration = true},
                                   W::GameSession::AuthorityProfileTestOnly{})
                             : std::make_unique<W::GameSession>(
                                   W::GameSession::AuthorityProfileOptions{},
                                   W::GameSession::AuthorityProfileTestOnly{}))
        , skeleton_{{anim::SkeletonJoint{}}}
        , clip_{.duration = 1.0f, .tracks = {}}
        , with_creatures_(with_creatures) {
        jobs_.startup(1);
        session_->SetActiveRegionsEnabled(mode.regional);
        session_->SetRootPath(root_.root_string());
        session_->SetJobSystem(&jobs_);
        session_->SetAetherStateEnabled(false);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    ~Rig() {
        session_.reset();
    }

    W::GameSession& session() {
        return *session_;
    }
    const W::GameSession& session() const {
        return *session_;
    }
    Luminumbra::Systems::PhysicsSystem& physics() {
        return *session_->GetPhysicsSystem();
    }
    double dt() const {
        return session_->GetSimulationClock().fixed_dt();
    }
    std::uint64_t first_tick() const {
        return session_->GetSimulationTickCount() + 1;
    }
    glm::vec3 Feet(float dx, float dz) const {
        const glm::vec3 spawn = session_->GetMetadata().spawnPoint;
        const float x = spawn.x + dx;
        const float z = spawn.z + dz;
        return {x, session_->GetWorldSystem()->GetTerrainHeightAt(x, z) + 1.0f, z};
    }
    entt::entity creature_body() const {
        return creature_body_;
    }
    entt::entity creature_legacy() const {
        return creature_legacy_;
    }
    std::size_t legacy_slot() const {
        return legacy_slot_;
    }
    std::array<std::size_t, 2> avatar_slots() const {
        return avatar_slots_;
    }

    // Opens the world and spawns the cast. Participants are added by the caller.
    void Open() {
        ASSERT_TRUE(session_->CreateTransientWorld("Body hosts", "1337", "default"));
        session_->SetReplicatedSimulationAnchors({});
        session_->PinActiveRegion(
            W::ActiveRegionLedger::region_at(session_->GetMetadata().spawnPoint), true);
        ASSERT_NE(session_->GetPhysicsSystem(), nullptr);
        avatar_slots_[0] = physics().create_avatar_character(Feet(0.0f, 0.0f));
        avatar_slots_[1] = physics().create_avatar_character(Feet(3.0f, 0.0f));
        legacy_slot_ = physics().create_avatar_character(Feet(9.0f, 0.0f));
        if (with_creatures_) {
            creature_body_ = MakeCreature(Feet(6.0f, 0.0f));
            creature_legacy_ = MakeCreature(Feet(12.0f, 0.0f));
        }
    }

    // The cast in registration order: avatar 10, avatar 20, creature 5.
    bool AddCast(std::uint64_t first_tick, std::uint64_t ticks, bool reversed) {
        std::vector<std::pair<body::BodyEntry, entt::entity>> cast;
        cast.emplace_back(MakeEntry(Key(body::BodyKind::Avatar, 10),
                                    Feet(0.0f, 0.0f),
                                    first_tick,
                                    ticks,
                                    static_cast<std::uint32_t>(avatar_slots_[0])),
                          entt::null);
        cast.emplace_back(MakeEntry(Key(body::BodyKind::Avatar, 20),
                                    Feet(3.0f, 0.0f),
                                    first_tick,
                                    ticks,
                                    static_cast<std::uint32_t>(avatar_slots_[1])),
                          entt::null);
        if (with_creatures_) {
            cast.emplace_back(
                MakeEntry(Key(body::BodyKind::Creature, 5), Feet(6.0f, 0.0f), first_tick, ticks),
                creature_body_);
        }
        if (reversed) {
            std::reverse(cast.begin(), cast.end());
        }
        bool ok = true;
        for (auto& member : cast) {
            ok = session_->AddBodyParticipant(std::move(member.first), member.second) && ok;
        }
        return ok;
    }

    const anim::AnimationPlayerComponent& PlayerOf(entt::entity entity) const {
        return session_->GetRegistry().get<anim::AnimationPlayerComponent>(entity);
    }

private:
    entt::entity MakeCreature(const glm::vec3& feet) {
        auto& registry = session_->GetRegistry();
        const auto entity = registry.create();
        registry.emplace<C::TransformComponent>(entity).position = feet;
        registry.emplace<C::CreatureComponent>(entity);
        const auto slot = physics().create_avatar_character(feet);
        registry.emplace<C::CreaturePhysicsComponent>(entity, slot);
        auto& player = registry.emplace<anim::AnimationPlayerComponent>(entity);
        player.skeleton = &skeleton_;
        player.clip = &clip_;
        return entity;
    }

    Luminumbra::TestSupport::HeadlessRoot root_;
    Luminumbra::JobSystem jobs_;
    std::unique_ptr<W::GameSession> session_;
    anim::Skeleton skeleton_;
    anim::AnimationClip clip_;
    bool with_creatures_ = true;
    std::array<std::size_t, 2> avatar_slots_{};
    std::size_t legacy_slot_ = 0;
    entt::entity creature_body_ = entt::null;
    entt::entity creature_legacy_ = entt::null;
};

std::array<std::uint32_t, 3> Bits(const glm::vec3& position) {
    return {std::bit_cast<std::uint32_t>(position.x),
            std::bit_cast<std::uint32_t>(position.y),
            std::bit_cast<std::uint32_t>(position.z)};
}

void ExpectNear(const glm::vec3& actual, const glm::vec3& expected) {
    EXPECT_NEAR(actual.x, expected.x, 2.0e-3f);
    EXPECT_NEAR(actual.y, expected.y, 2.0e-3f);
    EXPECT_NEAR(actual.z, expected.z, 2.0e-3f);
}

glm::vec3 FromMillimetres(const std::array<std::int64_t, 3>& mm) {
    return {static_cast<float>(static_cast<double>(mm[0]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[1]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[2]) / 1000.0)};
}

// Everything a run settles into, compared bit for bit between schedules.
std::vector<std::uint64_t> Snapshot(Rig& rig) {
    auto& session = rig.session();
    std::vector<std::uint64_t> words;
    words.push_back(session.GetSimulationTickCount());
    words.push_back(body::HashRegistry(session.BodyRoster()));
    words.push_back(session.BodyTrace().publication_hash);
    words.push_back(session.BodyTrace().published_steps);
    const auto push = [&](const glm::vec3& position) {
        for (const auto bits : Bits(position)) {
            words.push_back(bits);
        }
    };
    for (const std::size_t slot : rig.avatar_slots()) {
        push(rig.physics().get_avatar_position(slot));
    }
    push(rig.physics().get_avatar_position(rig.legacy_slot()));
    for (const entt::entity entity : {rig.creature_body(), rig.creature_legacy()}) {
        if (entity == entt::null) {
            continue;
        }
        push(session.GetRegistry().get<C::TransformComponent>(entity).position);
        words.push_back(std::bit_cast<std::uint64_t>(rig.PlayerOf(entity).time));
    }
    return words;
}

// Steps one tick per call and checks that the one-writer rules hold each time.
void ExpectOneWriterTicks(Rig& rig, SessionMode mode, std::uint64_t ticks) {
    auto& session = rig.session();
    const bool creatures = rig.creature_body() != entt::null;
    for (std::uint64_t k = 1; k <= ticks; ++k) {
        SCOPED_TRACE(::testing::Message() << "tick " << k);
        ASSERT_EQ(session.TickSimulation(rig.dt()), 1u);
        const auto& step = session.LastBodyStep();
        ASSERT_EQ(step.status, body::StepStatus::Published);
        ASSERT_EQ(step.published.size(), creatures ? 3u : 2u);
        const auto& trace = session.BodyTrace();
        EXPECT_EQ(trace.dispatches, k);
        EXPECT_EQ(trace.published_steps, k);
        EXPECT_EQ(trace.refused_steps, 0u);
        EXPECT_EQ(trace.view_unavailable, 0u);
        // One rigid update per admitted tick under a host; none from the session otherwise.
        EXPECT_EQ(trace.rigid_updates, mode.host ? k : 0u);
        // One avatar-pool update per tick: the host's, or the creature bridge's when
        // physics creatures exist, never both.
        EXPECT_EQ(trace.avatar_updates + trace.creature_avatar_updates,
                  mode.host || creatures ? k : 0u);
        EXPECT_EQ(trace.creature_avatar_updates, creatures ? k : 0u);
        // Each body's frozen slot carries the published anchor.
        for (const auto& publication : step.published) {
            const auto motion = session.BodyParticipantMotion(publication.key);
            if (!motion.has_value()) {
                FAIL() << "the body has no frozen motion slot";
            }
            ExpectNear(motion->position, FromMillimetres(publication.anchor_mm));
        }
        if (!creatures) {
            continue;
        }
        // One motion writer: the transform is the published anchor, not a legacy step.
        const auto* published = &step.published.front();
        for (const auto& publication : step.published) {
            if (publication.key.kind == body::BodyKind::Creature) {
                published = &publication;
            }
        }
        ExpectNear(session.GetRegistry().get<C::TransformComponent>(rig.creature_body()).position,
                   FromMillimetres(published->anchor_mm));
        // One pose writer: the body-owned rig and the generic sampler both advance once.
        EXPECT_EQ(trace.pose_samples, k);
        EXPECT_NEAR(
            rig.PlayerOf(rig.creature_body()).time, static_cast<double>(k) * rig.dt(), 1e-9);
        EXPECT_NEAR(
            rig.PlayerOf(rig.creature_legacy()).time, static_cast<double>(k) * rig.dt(), 1e-9);
    }
}

} // namespace

TEST(BodyTickOwnership, HostsOneWriterPerTick) {
    for (const SessionMode mode : kModes) {
        SCOPED_TRACE(::testing::Message() << "regional=" << mode.regional << " host=" << mode.host);
        Rig rig(mode, true);
        ASSERT_NO_FATAL_FAILURE(rig.Open());
        ASSERT_TRUE(rig.AddCast(rig.first_tick(), kTicks, false));
        ASSERT_TRUE(rig.session().BodyParticipationActive());
        ASSERT_EQ(rig.session().BodyParticipants().size(), 3u);
        ASSERT_NO_FATAL_FAILURE(ExpectOneWriterTicks(rig, mode, kTicks));
    }
}

TEST(BodyTickOwnership, HostsWorldWithoutCreaturesStillSteps) {
    for (const SessionMode mode : kModes) {
        SCOPED_TRACE(::testing::Message() << "regional=" << mode.regional << " host=" << mode.host);
        Rig rig(mode, false);
        ASSERT_NO_FATAL_FAILURE(rig.Open());
        ASSERT_TRUE(rig.AddCast(rig.first_tick(), kTicks, false));
        ASSERT_EQ(rig.session().BodyParticipants().size(), 2u);
        ASSERT_NO_FATAL_FAILURE(ExpectOneWriterTicks(rig, mode, kTicks));
        EXPECT_EQ(rig.session().BodyTrace().published_steps, kTicks);
    }
}

TEST(BodyTickOwnership, HostsMatchSingleStepsAcrossRetryCatchUpAndStorageOrder) {
    for (const SessionMode mode : kModes) {
        SCOPED_TRACE(::testing::Message() << "regional=" << mode.regional << " host=" << mode.host);
        // Reference: single ticks in registration order.
        Rig single(mode, true);
        ASSERT_NO_FATAL_FAILURE(single.Open());
        ASSERT_TRUE(single.AddCast(single.first_tick(), kTicks, false));
        for (std::uint64_t k = 0; k < kTicks; ++k) {
            ASSERT_EQ(single.session().TickSimulation(single.dt()), 1u);
        }
        const auto expected = Snapshot(single);
        ASSERT_EQ(single.session().BodyTrace().published_steps, kTicks);

        // Reordered storage with one catch-up frame of two ticks.
        Rig catchup(mode, true);
        ASSERT_NO_FATAL_FAILURE(catchup.Open());
        ASSERT_TRUE(catchup.AddCast(catchup.first_tick(), kTicks, true));
        ASSERT_EQ(catchup.session().TickSimulation(catchup.dt()), 1u);
        // The session clock caps a frame at two catch-up ticks.
        ASSERT_EQ(catchup.session().TickSimulation(2.25 * catchup.dt()), 2u);
        ASSERT_EQ(catchup.session().TickSimulation(catchup.dt()), 1u);
        EXPECT_EQ(Snapshot(catchup), expected);

        // A refused reservation spends nothing; the retry is a first attempt.
        Rig retry(mode, true);
        ASSERT_NO_FATAL_FAILURE(retry.Open());
        ASSERT_TRUE(retry.AddCast(retry.first_tick(), kTicks, false));
        ASSERT_EQ(retry.session().TickSimulation(retry.dt()), 1u);
        const auto before = Snapshot(retry);
        const auto trace_before = retry.session().BodyTrace();
        const auto filler_tick = retry.first_tick();
        for (std::uint64_t i = 0; i < kFillerCount; ++i) {
            ASSERT_TRUE(retry.session().AddBodyParticipant(MakeEntry(
                Key(body::BodyKind::Other, 1000 + i), retry.Feet(20.0f, 0.0f), filler_tick, 1)));
        }
        EXPECT_EQ(retry.session().TickSimulation(retry.dt()), 0u);
        EXPECT_EQ(retry.session().GetSimulationTickCount(), filler_tick - 1);
        EXPECT_EQ(retry.session().BodyTrace().dispatches, trace_before.dispatches);
        EXPECT_EQ(retry.session().BodyTrace().rigid_updates, trace_before.rigid_updates);
        EXPECT_EQ(retry.session().BodyTrace().pose_samples, trace_before.pose_samples);
        for (std::uint64_t i = 0; i < kFillerCount; ++i) {
            ASSERT_TRUE(
                retry.session().RemoveBodyParticipant(Key(body::BodyKind::Other, 1000 + i)));
        }
        // The roster hash and every settled value are what they were before the refusal.
        EXPECT_EQ(Snapshot(retry), before);
        ASSERT_EQ(retry.session().TickSimulation(0.0), 1u);
        for (std::uint64_t k = 2; k < kTicks; ++k) {
            ASSERT_EQ(retry.session().TickSimulation(retry.dt()), 1u);
        }
        EXPECT_EQ(Snapshot(retry), expected);
    }
}

TEST(BodyTickOwnership, HostsApplyQueuedImpulseOnceAtTheNextStep) {
    for (const SessionMode mode : kModes) {
        SCOPED_TRACE(::testing::Message() << "regional=" << mode.regional << " host=" << mode.host);
        Rig rig(mode, true);
        ASSERT_NO_FATAL_FAILURE(rig.Open());
        ASSERT_TRUE(rig.AddCast(rig.first_tick(), kTicks, false));
        const body::BodyKey key = Key(body::BodyKind::Avatar, 10);
        const std::uint64_t first = rig.first_tick();
        // Produced during the first tick: the first step must not see it.
        ASSERT_TRUE(rig.session().QueueBodyImpulse(key, {900, 0, 0}, first));
        const std::array<std::int32_t, 3> none{};
        const std::array<std::int32_t, 3> pushed{900, 0, 0};
        const std::array<std::array<std::int32_t, 3>, 3> expected{none, pushed, none};
        for (std::size_t k = 0; k < expected.size(); ++k) {
            SCOPED_TRACE(::testing::Message() << "step " << k);
            ASSERT_EQ(rig.session().TickSimulation(rig.dt()), 1u);
            const auto& step = rig.session().LastBodyStep();
            ASSERT_EQ(step.status, body::StepStatus::Published);
            const body::BodyPublication* avatar = nullptr;
            for (const auto& publication : step.published) {
                if (publication.key == key) {
                    avatar = &publication;
                }
            }
            ASSERT_NE(avatar, nullptr);
            EXPECT_EQ(avatar->impulse_applied_mm_s, expected[k]);
        }
    }
}

TEST(BodyTickOwnership, HostsRefuseACreatureItsRegionalControllerOwns) {
    namespace Comp = Luminumbra::Components;
    Rig rig(kModes[0], true);
    ASSERT_NO_FATAL_FAILURE(rig.Open());
    auto& registry = rig.session().GetRegistry();
    const auto entity = registry.create();
    registry.emplace<Comp::TransformComponent>(entity);
    auto& controller = registry.emplace<Comp::CreatureControllerComponent>(entity);
    const auto add = [&] {
        return rig.session().AddBodyParticipant(
            MakeEntry(Key(body::BodyKind::Creature, 77), rig.Feet(6.0f, 0.0f), rig.first_tick(), 1),
            entity);
    };
    controller.physics_controlled = true;
    EXPECT_FALSE(add());
    EXPECT_TRUE(rig.session().BodyParticipants().empty());
    controller.physics_controlled = false;
    EXPECT_TRUE(add());
}

TEST(BodyTickOwnership, HostsEmptyRosterLeavesTheLegacyHostsAlone) {
    for (const SessionMode mode : kModes) {
        SCOPED_TRACE(::testing::Message() << "regional=" << mode.regional << " host=" << mode.host);
        Rig rig(mode, true);
        ASSERT_NO_FATAL_FAILURE(rig.Open());
        EXPECT_FALSE(rig.session().BodyParticipationActive());
        for (std::uint64_t k = 1; k <= kTicks; ++k) {
            ASSERT_EQ(rig.session().TickSimulation(rig.dt()), 1u);
        }
        const auto& trace = rig.session().BodyTrace();
        EXPECT_EQ(trace.dispatches, 0u);
        EXPECT_EQ(trace.published_steps, 0u);
        EXPECT_EQ(trace.pose_samples, 0u);
        EXPECT_EQ(trace.publication_hash, 0u);
        EXPECT_EQ(rig.session().BodyCollisionView(), nullptr);
        EXPECT_EQ(rig.session().LastBodyStep().status, body::StepStatus::Idle);
        // The generic sampler owns every untagged rig.
        EXPECT_NEAR(
            rig.PlayerOf(rig.creature_body()).time, static_cast<double>(kTicks) * rig.dt(), 1e-9);
        EXPECT_EQ(trace.creature_avatar_updates, kTicks);
        EXPECT_EQ(trace.rigid_updates, mode.host ? kTicks : 0u);
    }
}

TEST(BodyTickOwnership, HostsRunnerMirrorsPublishedBodiesIntoItsAvatars) {
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::Server::ServerWorldRunnerConfig config;
    config.root_path = root.root_string();
    config.seed = "1337";
    config.surface_radius = 1;
    config.collision_radius = 1;
    config.avatar_count = 3;
    config.autosave_interval_ticks = 0;
    config.finite_hydrology = false;
    Luminumbra::Server::ServerWorldRunner runner(config);
    ASSERT_TRUE(runner.Boot());
    auto& session = *runner.Session();
    ASSERT_EQ(runner.Avatars().size(), 3u);
    const std::uint64_t first = session.GetSimulationTickCount() + 1;
    // Avatars 0 and 1 become bodies; avatar 2 stays with the legacy writer.
    for (std::uint32_t slot = 0; slot < 2; ++slot) {
        const auto& avatar = runner.Avatars()[slot];
        ASSERT_TRUE(session.AddBodyParticipant(MakeEntry(
            Key(body::BodyKind::Avatar, slot + 1), avatar.position, first, kTicks, slot)));
    }
    const auto report = runner.RunFixedTicks(kTicks);
    ASSERT_EQ(report.ticks_executed, kTicks);
    EXPECT_EQ(session.BodyTrace().published_steps, kTicks);
    EXPECT_EQ(session.BodyTrace().refused_steps, 0u);
    for (std::uint32_t slot = 0; slot < 2; ++slot) {
        const auto motion = session.BodyParticipantMotion(Key(body::BodyKind::Avatar, slot + 1));
        if (!motion.has_value()) {
            FAIL() << "the body has no frozen motion slot";
        }
        EXPECT_EQ(Bits(runner.Avatars()[slot].position), Bits(motion->position));
        EXPECT_EQ(Bits(runner.Avatars()[slot].velocity), Bits(motion->velocity));
    }
    runner.Shutdown();
}
