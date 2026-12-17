// Shared neutral motion fixture. The authority produces the NPC command, the
// human captures it independently, and prediction sees only canonical bytes.
#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/ai/CreatureBodyIntent.h"
#include "luminumbra_common/ai/CreatureBrainSystem.h"
#include "luminumbra_common/ai/InstinctLocomotionSystem.h"
#include "luminumbra_common/ai/SteeringConsumer.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyNavigation.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/components/ScavengerComponent.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace ai = luminumbra::ai;
namespace body = luminumbra::body;
namespace C = Luminumbra::Components;
using body::RouteReason;
using body::TravelMode;

constexpr body::BodyKey kActor{body::BodyKind::Creature, 37, 2};
constexpr float kDt = 1.0f / 30.0f;

std::shared_ptr<const body::BodyProfile> Biped() {
    body::RigGeometry rig;
    rig.envelope = {1800000, 300000, 350000};
    rig.capabilities = body::kCapBipedGait;
    constexpr auto document = R"({
        "schema":"luminumbra.body_profile.v1", "id":"test.biped", "revision":1,
        "rig":{"plan":"biped","authority":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
        "physical":{"mass_g":70000,"media":["ground"],"materials":[1]},
        "capabilities":["biped_gait"],
        "features":[{"id":"neutral","module":1,"api":{"major":1,"minor":0},
                     "phase":"motion","writes":["root"],"capabilities":["biped_gait"],
                     "verbs":["core.jump","core.traverse","handling.use"]}]
    })";
    body::ProfileInputs inputs{};
    inputs.rig = &rig;
    inputs.rig_authority = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    inputs.profile = document;
    body::ProfileError error;
    std::shared_ptr<const body::BodyProfile> profile;
    if (!body::CompileBodyProfile(inputs, profile, error))
        throw std::runtime_error(error.rule + " " + error.message);
    EXPECT_EQ(profile->authority_sha256,
              "691eaadef5c72eb03ccda28dd60a507ab6b58c20f842c482ba4846bd8f22d71d");
    return profile;
}

body::BodyEntry Actor() {
    body::BodyState state;
    state.key = kActor;
    state.session_epoch = 9;
    state.control_epoch = 3;
    state.position_mm = {0, 1000000, 0};
    state.stamina = 10000;
    body::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes[0] = {0, 0, {0, 300, 0}, {0, 1500, 0}, 300};
    body::BodyEntry entry(state, shapes);
    // This fixture implements locomotion only, on all three paths.
    entry.legality = [](const body::LegalityQuery&) {
        return body::LegalityVerdict::Refuse(0);
    };
    return entry;
}

entt::entity Creature(entt::registry& registry, float stamina = 1.0f) {
    const auto e = registry.create();
    registry.emplace<C::TransformComponent>(e).position = {0, 1000, 0};
    registry.emplace<C::CreatureComponent>(e).stamina = stamina;
    return e;
}

ai::BodyWishSource& Bind(entt::registry& registry, entt::entity e) {
    return registry.emplace<ai::BodyWishSource>(e, kActor);
}

// Retain each old writer as a negative control. Inspect immediately after
// the brain: the eventual transform and resource mirror could hide both bugs.
void CheckBrain(bool participant) {
    for (const auto action :
         {ai::CreatureAction::Wander, ai::CreatureAction::Rest, ai::CreatureAction::Sleep}) {
        SCOPED_TRACE(testing::Message() << "tick 1 owner 37 action " << static_cast<int>(action)
                                        << " participant " << participant);
        entt::registry registry;
        const bool moving = action == ai::CreatureAction::Wander;
        const float initial = moving ? 1.0f : 0.25f;
        const auto e = Creature(registry, initial);
        auto& creature = registry.get<C::CreatureComponent>(e);
        if (action == ai::CreatureAction::Sleep) {
            creature.energy = 0.0f;
            registry.emplace<C::CircadianComponent>(e).activity = 0.0f;
        }
        if (participant)
            Bind(registry, e);
        EXPECT_EQ(ai::RunCreatureBrainSystemOnTick(registry, kDt).updated, 1);
        ASSERT_EQ(creature.last_action, static_cast<int>(action));
        const auto& position = registry.get<C::TransformComponent>(e).position;
        if (participant) {
            EXPECT_EQ(position.x, 0.0f) << "direct X";
            EXPECT_EQ(position.z, 0.0f) << "direct Z";
            EXPECT_EQ(creature.stamina, initial) << (moving ? "movement drain" : "rest recovery");
        } else {
            EXPECT_EQ(position.x, creature.wish_x * kDt);
            EXPECT_EQ(position.z, creature.wish_z * kDt);
            EXPECT_EQ(creature.stamina, initial + (moving ? -0.1f : 0.3f) * kDt);
            if (moving) {
                EXPECT_NE(position.x, 0.0f);
            }
        }
    }
}

void ComparePublication(const body::BodyPublication& actual,
                        const body::BodyPublication& reference) {
    SCOPED_TRACE(testing::Message() << "tick " << actual.tick << " owner " << actual.key.id);
    EXPECT_EQ(actual.state.position_mm, reference.state.position_mm);
    EXPECT_EQ(actual.state.velocity_mm_s, reference.state.velocity_mm_s);
    EXPECT_EQ(actual.state.stamina, reference.state.stamina);
    EXPECT_EQ(actual.state.ledger, reference.state.ledger);
    std::vector<std::uint8_t> left, right;
    ASSERT_TRUE(body::EncodeState(actual.state, left).ok());
    ASSERT_TRUE(body::EncodeState(reference.state, right).ok());
    EXPECT_EQ(left, right);
    EXPECT_EQ(actual.pose_begin, reference.pose_begin);
    EXPECT_EQ(actual.pose_end, reference.pose_end);
    EXPECT_EQ(actual.contacts, reference.contacts);
    EXPECT_EQ(actual.pair_contacts, reference.pair_contacts);
    EXPECT_EQ(actual.stamina_cost, reference.stamina_cost);
    EXPECT_EQ(body::HashPublication(actual), body::HashPublication(reference));
}

void CheckSettlement(entt::registry& registry,
                     entt::entity e,
                     std::uint64_t tick,
                     const body::BodyPublication& settled) {
    const auto& source = registry.get<ai::BodyWishSource>(e);
    EXPECT_EQ(settled.tick, tick);
    if (tick == 1) {
        ASSERT_FALSE(settled.contacts.empty());
    }
    for (const auto& contact : settled.contacts)
        EXPECT_EQ(body::TargetDigest(contact.target), 0xa578015021fcacdeULL);
    EXPECT_EQ(settled.state.pitch, 256);
    EXPECT_EQ(settled.state.position_mm[0], 0);
    EXPECT_LE(settled.state.position_mm[2], 50);
    EXPECT_EQ(registry.get<C::TransformComponent>(e).position.z,
              static_cast<float>(static_cast<double>(settled.state.position_mm[2]) / 1000.0));
    EXPECT_EQ(settled.stamina_cost, 3U);
    EXPECT_EQ(settled.state.stamina, 10000U - tick * 3);
    EXPECT_EQ(source.mirrors, tick);
    ai::MirrorCreatureStamina(registry, e, settled);
    EXPECT_EQ(source.mirrors, tick);
    EXPECT_EQ(registry.get<C::CreatureComponent>(e).stamina,
              static_cast<float>(settled.state.stamina) / 10000.0f);
}

void RunServer(bool reversed, std::vector<std::uint64_t>& trace) {
    using Session = Luminumbra::world::GameSession;
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(reversed ? 2 : 1);
    auto session = std::make_unique<Session>(Session::AuthorityProfileOptions{},
                                             Session::AuthorityProfileTestOnly{});
    session->SetActiveRegionsEnabled(false);
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetAetherStateEnabled(false);
    ASSERT_TRUE(session->CreateTransientWorld("Body source", "1337", "default"));
    auto& registry = session->GetRegistry();
    const auto first = reversed ? registry.create() : entt::null;
    const auto e = Creature(registry);
    const auto target = reversed ? first : registry.create();
    registry.emplace<C::TransformComponent>(target).position = {0, 1000, 8};
    auto& opportunity = registry.emplace<C::OpportunityComponent>(target);
    opportunity.id = "north";
    opportunity.action = "seek";
    opportunity.need = "food";
    opportunity.satisfaction = 1;
    registry.emplace<C::NeedsComponent>(e).needs.push_back({"food", 1, 0});
    registry.emplace<C::InstinctAgentComponent>(e).replan_interval_ticks = 1;
    registry.emplace<C::LocomotionProfile>(e).move_speed = 2;
    ASSERT_TRUE(session->AddBodyParticipant(Actor(), e));
    auto& source = registry.get<ai::BodyWishSource>(e);
    source.profile = Biped();
    source.base = ai::WishBase::Instinct;
    source.requests.effort = 0x3000;
    source.requests.look_pitch = 256;
    source.requests.held = body::kHeldAim;
    body::BodyEdge use;
    use.verb_namespace = body::verbs::kHandling;
    use.verb = body::verbs::kUse;
    source.requests.edges.push_back(use);
    use.direction = body::EdgeDirection::Up;
    source.requests.edges.push_back(use);

    // A high, isolated course. The wall meets the capsule during tick one.
    body::SolidDescriptor wall;
    wall.key = {42, 3, 0};
    wall.center = {0, 1001, 0.4f};
    wall.half_extents = {2, 3, 0.05f};
    ASSERT_TRUE(session->GetPhysicsSystem()->register_collision_solid(wall));
    body::SweepCandidate obstacle;
    ASSERT_EQ(body::BoxCandidate(wall, obstacle), body::SweepFault::None);
    body::StepHooks hooks;
    hooks.candidates = [&](const body::BodyKey&,
                           const body::BodyState&,
                           body::CandidateSet& set,
                           body::WorkBudget& budget) {
        return body::AddCandidate(set, obstacle, budget);
    };
    body::BodyRegistry human;
    auto entry = Actor();
    ASSERT_TRUE(human.Add(entry));
    body::BodyRegistry prediction;
    ASSERT_TRUE(prediction.Add(entry));
    body::IntentCapture capture(kActor, 9, 3, source.profile->verbs);
    // Independent FNV-1a pins over the little-endian, version-one commands.
    constexpr auto hashes = std::to_array<std::uint64_t>(
        {0x758d3434321755c8ULL, 0x8bf855ee31e9c87dULL, 0x91211908335cdaddULL});
    std::size_t hits = 0;
    for (std::uint64_t tick = 1; tick <= 3; ++tick) {
        SCOPED_TRACE(testing::Message() << "tick " << tick << " owner 37 reversed " << reversed);
        body::PollInput poll;
        poll.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = body::kAxisMax;
        poll.pace = 32768;
        poll.effort = 0x3000;
        poll.held = body::kHeldAim;
        if (tick == 1) {
            poll.look_pitch = 256;
            use.direction = body::EdgeDirection::Down;
            poll.edges.push_back(use);
            use.direction = body::EdgeDirection::Up;
            poll.edges.push_back(use);
        }
        EXPECT_TRUE(capture.Capture(poll).refused.empty());
        const auto command = capture.Seal(tick, 1).commands.at(0);
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1U);
        const auto& server = session->LastBodyStep();
        ASSERT_EQ(server.status, body::StepStatus::Published);
        ASSERT_EQ(server.published.size(), 1U);
        EXPECT_EQ(registry.get<C::InstinctAgentComponent>(e).plans_executed, tick);
        EXPECT_EQ(registry.get<C::LocomotionIntentComponent>(e).wish_xz.y, 2.0f);
        EXPECT_EQ(source.sealed.axes, command.axes);
        EXPECT_EQ(source.sealed.pace, command.pace);
        EXPECT_EQ(source.sealed.edges, command.edges);
        ASSERT_EQ(source.sealed, command);
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(body::EncodeIntent(source.sealed, bytes).ok());
        EXPECT_EQ(body::HashBytes(bytes), hashes.at(tick - 1));
        EXPECT_EQ(source.edges.accepted, tick == 1 ? 2U : 0U);
        EXPECT_EQ(source.edges.peak, 2U);
        trace.push_back(body::HashBytes(bytes));
        body::BodyIntentV1 decoded;
        ASSERT_TRUE(body::DecodeIntent(bytes, decoded).ok());
        ASSERT_EQ(human.entries()[0].ledger.Admit(command).status, body::AdmitStatus::Accepted);
        ASSERT_EQ(prediction.entries()[0].ledger.Admit(decoded).status,
                  body::AdmitStatus::Accepted);
        const auto expected = body::StepBodies(human, tick, hooks);
        const auto replayed = body::StepBodies(prediction, tick, hooks);
        ASSERT_EQ(expected.published.size(), 1U);
        ASSERT_EQ(replayed.published.size(), 1U);
        EXPECT_EQ(registry.get<C::InstinctAgentComponent>(e).plans_executed, tick)
            << "prediction planner visits";
        EXPECT_EQ(server.visits, expected.visits);
        ASSERT_EQ(server.visits.size(), 9U);
        EXPECT_EQ(server.visits.back().stage, body::StepStage::Publish);
        const auto& settled = server.published.front();
        ComparePublication(settled, expected.published.front());
        ComparePublication(settled, replayed.published.front());
        CheckSettlement(registry, e, tick, settled);
        hits += settled.contacts.size();
        trace.push_back(body::HashPublication(settled));
    }
    EXPECT_GT(hits, 0U);
    EXPECT_TRUE(session->RemoveBodyParticipant(kActor));
    EXPECT_FALSE(registry.all_of<ai::BodyWishSource>(e));
}

void CheckModifiers(ai::WishBase base) {
    SCOPED_TRACE(testing::Message() << "tick 1 owner 37 base " << static_cast<int>(base));
    entt::registry registry;
    const auto e = Creature(registry);
    auto& source = Bind(registry, e);
    source.profile = Biped();
    source.base = base;
    auto& creature = registry.get<C::CreatureComponent>(e);
    creature.is_predator = true;
    creature.move_speed = 2;
    auto& water = registry.emplace<C::ThirstComponent>(e);
    water.thirst = water.water_proximity = 1;
    water.wish_x = 8; // stale last-tick direction must not be applied
    const auto target = registry.create();
    registry.emplace<C::TransformComponent>(target).position = {0, 1000, 8};
    registry.emplace<C::LocomotionProfile>(e).move_speed = 2;
    registry.emplace<C::ActionPlanComponent>(e).plan.push_back({"seek", target});
    ASSERT_EQ(ai::RunInstinctLocomotionOnTick(registry).agents_steered, 1U);
    ASSERT_EQ(ai::RunCreatureBrainSystemOnTick(registry, kDt).updated, 1);
    EXPECT_EQ(creature.last_action, static_cast<int>(ai::CreatureAction::Drink));
    EXPECT_EQ(creature.wish_x, 0);
    EXPECT_EQ(creature.wish_z, base == ai::WishBase::Instinct ? 2 : 0);

    auto& pack = registry.emplace<C::PackHunterComponent>(e);
    pack.in_pack = 1;
    pack.coord_x = 1;
    registry.emplace<C::MigratoryComponent>(e).wish_x = -0.5f;
    registry.emplace<C::TerritoryBiasComponent>(e).wish_z = 1.25f;
    const auto stats = ai::RunSteeringConsumerOnTick(registry);
    EXPECT_EQ(stats.packed, 1);
    EXPECT_EQ(stats.migrated, 1);
    EXPECT_EQ(stats.homed, 1);
    EXPECT_EQ(creature.wish_x, 2.5f);
    EXPECT_EQ(creature.wish_z, 1.25f);
    water.wish_x = 0;
    water.wish_z = 0.75f;
    registry.emplace<C::ScavengerComponent>(e).wish_x = -1;
    ai::BlendCreatureSurvivalWishes(registry, nullptr);
    EXPECT_EQ(creature.wish_x, 1.5f);
    EXPECT_EQ(creature.wish_z, 2);
    auto entry = Actor();
    ASSERT_TRUE(ai::SubmitCreatureIntent(registry, e, entry));
    // A 3-4-5 triangle at 2.5 m/s against the neutral 4 m/s module.
    EXPECT_EQ(source.sealed.axes[0], 19660);
    EXPECT_EQ(source.sealed.axes[1], 26214);
    EXPECT_EQ(source.sealed.pace, 40959);
}

void CheckTargets(bool reversed) {
    entt::registry registry;
    const auto prey = Creature(registry);
    Bind(registry, prey).profile = Biped();
    for (int i = 0; i < 2; ++i) {
        const bool east = (i == 0) != reversed;
        const auto predator = Creature(registry);
        registry.emplace<C::SimulationIdentityComponent>(predator).id = east ? 10 : 20;
        registry.get<C::TransformComponent>(predator).position.x = east ? 0.25f : -0.25f;
        registry.get<C::CreatureComponent>(predator).is_predator = true;
    }
    ai::RunCreatureBrainSystemOnTick(registry, kDt);
    const auto& creature = registry.get<C::CreatureComponent>(prey);
    EXPECT_FALSE(creature.eaten);
    EXPECT_EQ(creature.last_action, static_cast<int>(ai::CreatureAction::Flee));
    EXPECT_LT(creature.wish_x, 0);
    EXPECT_EQ(creature.wish_z, 0);
}

body::BodyIntentV1 Flock(bool reversed) {
    entt::registry registry;
    const auto e = Creature(registry);
    auto& source = Bind(registry, e);
    source.profile = Biped();
    source.base = ai::WishBase::Instinct;
    const auto target = registry.create();
    registry.emplace<C::TransformComponent>(target).position = {0, 1000, 9};
    registry.emplace<C::ActionPlanComponent>(e).plan.push_back({"seek", target});
    auto& profile = registry.emplace<C::LocomotionProfile>(e);
    profile.cohesion_strength = 0;
    profile.alignment_strength = 0.5f;
    // Only stable order preserves the small third heading in the sum.
    constexpr auto headings = std::to_array<float>({2, -2, 1e-8f});
    for (std::size_t i = 0; i < headings.size(); ++i) {
        const auto index = reversed ? headings.size() - 1 - i : i;
        const auto other = registry.create();
        registry.emplace<C::SimulationIdentityComponent>(other).id = index + 1;
        registry.emplace<C::TransformComponent>(other).position = {3, 1000, 0};
        registry.emplace<C::ActionPlanComponent>(other);
        registry.emplace<C::LocomotionProfile>(other);
        registry.emplace<C::LocomotionIntentComponent>(other).wish_xz = {headings[index], 0};
    }
    const auto stats = ai::RunInstinctLocomotionOnTick(registry);
    EXPECT_GT(stats.neighbor_candidates_examined, 0U);
    ai::RunCreatureBrainSystemOnTick(registry, kDt);
    auto entry = Actor();
    EXPECT_TRUE(ai::SubmitCreatureIntent(registry, e, entry));
    EXPECT_GT(source.sealed.axes[0], 0);
    return source.sealed;
}

TEST(BodySourceEquivalence, AdmissionAndRetry) {
    entt::registry registry;
    const auto e = Creature(registry);
    auto& source = Bind(registry, e);
    source.profile = Biped();
    auto& creature = registry.get<C::CreatureComponent>(e);
    body::BodyRegistry roster;
    ASSERT_TRUE(roster.Add(Actor()));
    auto& entry = roster.entries().front();
    creature.wish_x = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(ai::SubmitCreatureIntent(registry, e, entry));
    EXPECT_EQ(source.status, ai::WishStatus::InvalidWish);
    creature.wish_x = 1;
    source.requests.edges.resize(body::kMaxNewEdgesPerCommand + 1);
    EXPECT_FALSE(ai::SubmitCreatureIntent(registry, e, entry));
    EXPECT_EQ(source.status, ai::WishStatus::Capacity);
    EXPECT_EQ(source.edges.rejected, 9U);
    source.requests.edges.resize(1);
    auto& edge = source.requests.edges.front();
    edge.verb_namespace = body::verbs::kCore;
    edge.verb = body::verbs::kStanceStep;
    EXPECT_FALSE(ai::SubmitCreatureIntent(registry, e, entry));
    EXPECT_EQ(source.status, ai::WishStatus::UnsupportedEdge);
    EXPECT_EQ(entry.ledger.buffered_commands(), 0U);
    edge.verb = body::verbs::kJump;
    source.requests.look_yaw = 31 * 256;
    ASSERT_TRUE(ai::SubmitCreatureIntent(registry, e, entry));
    const auto sealed = source.sealed;
    ASSERT_EQ(sealed.edges.size(), 1U);
    EXPECT_EQ(sealed.edges.front().sequence, 1U);
    EXPECT_EQ(sealed.look_yaw, 30 * 256);
    EXPECT_EQ(sealed.axes[1], 16384);
    body::StepHooks refuse;
    refuse.settle = [](const auto&, const auto&) {
        return false;
    };
    EXPECT_EQ(body::StepBodies(roster, 1, refuse).status, body::StepStatus::Refused);
    EXPECT_EQ(source.mirrors, 0U);
    source.requests.edges = sealed.edges;
    creature.wish_x = 0;
    ASSERT_TRUE(ai::SubmitCreatureIntent(registry, e, entry));
    EXPECT_EQ(source.sealed, sealed);
    ASSERT_EQ(body::StepBodies(roster, 1).status, body::StepStatus::Published);
    ASSERT_TRUE(ai::SubmitCreatureIntent(registry, e, entry));
    EXPECT_EQ(source.sealed.look_yaw, 256);
    EXPECT_EQ(source.sealed.pace, 0);
    ASSERT_EQ(source.sealed.edges.size(), 1U);
    EXPECT_EQ(source.sealed.edges.front().sequence, 2U);
}

TEST(BodySourceEquivalence, Writers) {
    CheckModifiers(ai::WishBase::Brain);
    CheckModifiers(ai::WishBase::Instinct);
    CheckTargets(false);
    CheckTargets(true);
    EXPECT_EQ(Flock(false), Flock(true));
    CheckBrain(false);
    CheckBrain(true);
    std::vector<std::uint64_t> first, second;
    RunServer(false, first);
    RunServer(true, second);
    ASSERT_EQ(first.size(), 6U);
    EXPECT_EQ(first, second);
}

constexpr ai::GridCoord kStart{0, 0};
constexpr ai::GridCoord kTurn{1, 1};
constexpr ai::GridCoord kGoal{2, 0};

body::NavigationMap Course() {
    body::NavigationLink jump;
    jump.id = 7;
    jump.from = kStart;
    jump.to = kGoal;
    jump.mode = TravelMode::Jump;
    jump.clearance_mm = 1800;
    jump.width_mm = 600;
    jump.reach_mm = 1000;
    jump.slope_mdeg = 45000;
    jump.takeoff = jump.landing = true;
    jump.max_load_g = 40000;
    jump.requires_sound_legs = true;
    jump.stamina = 250;
    jump.cost = 5;
    auto walk = jump;
    walk.id = 8;
    walk.mode = TravelMode::Walk;
    walk.to = kTurn;
    walk.reach_mm = 0;
    walk.requires_sound_legs = false;
    walk.max_load_g = 80000;
    walk.stamina = 0;
    walk.cost = 10;
    auto finish = walk;
    finish.id = 9;
    finish.from = kTurn;
    finish.to = kGoal;
    return {ai::NavGrid(3, 2, {1, 1, 1, 1, 1, 1}), 61, {jump, walk, finish}};
}

void CheckFilters(const body::NavigationQuery& query) {
    auto map = Course();
    const auto route = body::PlanRoute(query, map, kStart, kGoal);
    ASSERT_EQ(route.reason, RouteReason::None);
    ASSERT_EQ(route.path.size(), 1U);
    EXPECT_EQ(route.path.front().id, 7U);
    EXPECT_EQ(route.cost, 5U);
    EXPECT_EQ(route.links.attempted, 3U);
    EXPECT_EQ(route.links.accepted, 3U);
    const auto reject = [&](auto change, RouteReason reason) {
        auto blocked = Course();
        blocked.links.resize(1);
        change(blocked.links.front());
        const auto result = body::PlanRoute(query, blocked, kStart, kGoal);
        EXPECT_EQ(result.reason, reason);
        EXPECT_TRUE(result.path.empty()) << "no implicit grid bypass";
        EXPECT_EQ(result.links.rejected, 1U);
    };
    reject([](auto& l) { --l.clearance_mm; }, RouteReason::Clearance);
    reject([](auto& l) { --l.width_mm; }, RouteReason::Clearance);
    reject([](auto& l) { ++l.reach_mm; }, RouteReason::Reach);
    reject([](auto& l) { ++l.slope_mdeg; }, RouteReason::Slope);
    reject([](auto& l) { l.takeoff = false; }, RouteReason::Support);
    reject([](auto& l) { l.landing = false; }, RouteReason::Support);
    reject([](auto& l) { l.medium = body::kMediumWater; }, RouteReason::Medium);
    reject([](auto& l) { l.depth_mm = 1; }, RouteReason::Depth);
    reject([](auto& l) { ++l.stamina; }, RouteReason::Stamina);
    reject([](auto& l) { l.cost = 101; }, RouteReason::Cost);
    reject([](auto& l) { l.cost = 0; }, RouteReason::Cost);
    auto without_jump = query.profile;
    constexpr int kJumpIndex = body::VerbIndex(body::verbs::kCore, body::verbs::kJump);
    static_assert(kJumpIndex >= 0 && kJumpIndex < 64);
    without_jump.verbs.core_handling_mask &= ~(1ULL << kJumpIndex);
    const body::NavigationQuery restricted{without_jump, query.limits, query.stamina};
    EXPECT_EQ(body::CheckLink(restricted, map.grid, map.links.front()), RouteReason::Disabled);
    const auto detour = body::PlanRoute(restricted, map, kStart, kGoal);
    ASSERT_EQ(detour.path.size(), 2U);
    EXPECT_EQ(detour.path.front().mode, TravelMode::Walk);
    auto parallel = map;
    auto equal = map.links.front();
    equal.id = 3;
    parallel.links.push_back(equal);
    EXPECT_EQ(body::PlanRoute(query, parallel, kStart, kGoal).path, std::vector{equal});
    std::reverse(parallel.links.begin(), parallel.links.end());
    EXPECT_EQ(body::PlanRoute(query, parallel, kStart, kGoal).path, std::vector{equal});
    parallel.links.push_back(equal);
    const auto ambiguous = body::PlanRoute(query, parallel, kStart, kGoal);
    EXPECT_EQ(ambiguous.reason, RouteReason::Invalid);
    EXPECT_EQ(ambiguous.links.rejected, 5U);
    auto large = map;
    large.grid = ai::NavGrid(body::kNavigationCells + 1, 1, {});
    const auto over = body::PlanRoute(query, large, kStart, kGoal);
    EXPECT_EQ(over.reason, RouteReason::Budget);
    EXPECT_EQ(over.links.rejected, 3U);
    auto high = map.links[1];
    high.rise_mm = 351;
    EXPECT_EQ(body::CheckLink(query, map.grid, high), RouteReason::Step);
    high.rise_mm = 350;
    EXPECT_EQ(body::CheckLink(query, map.grid, high), RouteReason::None);
    const ai::NavGrid blocked(3, 2, {1, 0, 1, 1, 1, 1});
    EXPECT_EQ(body::CheckLink(query, blocked, high), RouteReason::Blocked);
    auto policy = query.limits;
    policy.traversal_enabled = false;
    auto traversal = map.links.front();
    traversal.mode = TravelMode::Traverse;
    EXPECT_EQ(body::CheckLink(query, map.grid, traversal), RouteReason::None);
    EXPECT_EQ(body::CheckLink({query.profile, policy, 250}, map.grid, traversal),
              RouteReason::Disabled);

    map.links.front().cost = 21;
    const auto cheap = body::PlanRoute(query, map, kStart, kGoal);
    ASSERT_EQ(cheap.path.size(), 2U);
    EXPECT_EQ(cheap.cost, 20U);
    std::reverse(map.links.begin(), map.links.end());
    EXPECT_EQ(body::PlanRoute(query, map, kStart, kGoal).path, cheap.path);
    // Arrival at the corner must resample support even with the same generation.
    auto walking = cheap;
    map.links.front().landing = false;
    EXPECT_EQ(body::RecheckRoute(query, map, kTurn, walking), RouteReason::Support);
    EXPECT_TRUE(walking.path.empty());
    EXPECT_EQ(walking.reason, RouteReason::Support);

    const auto changed = [&](auto change, RouteReason reason) {
        auto course = Course();
        auto limits = query.limits;
        auto cached = route;
        change(limits, course);
        EXPECT_EQ(
            body::RecheckRoute({query.profile, limits, query.stamina}, course, kStart, cached),
            reason);
        EXPECT_EQ(cached.generation, course.generation);
        EXPECT_EQ(cached.limits, limits);
        EXPECT_EQ(cached.links.peak, 3U);
        ASSERT_FALSE(cached.path.empty());
        if (reason == RouteReason::Load || reason == RouteReason::Injury) {
            EXPECT_EQ(cached.path.front().mode, TravelMode::Walk);
        }
    };
    changed([](auto& limits, auto&) { ++limits.load_g; }, RouteReason::Load);
    changed([](auto& limits, auto&) { limits.injured = true; }, RouteReason::Injury);
    changed([](auto& limits, auto&) { ++limits.policy_revision; }, RouteReason::PolicyChanged);
    changed([](auto&, auto& course) { ++course.generation; }, RouteReason::GeometryChanged);
    auto cached = route;
    EXPECT_EQ(body::RecheckRoute({query.profile, query.limits, 249}, Course(), kStart, cached),
              RouteReason::Stamina);
    EXPECT_EQ(cached.path, cheap.path);
}

TEST(BodySourceEquivalence, Replan) {
    const auto profile = Biped();
    body::NavigationLimits limits;
    limits.reach_mm = 1000;
    limits.max_link_cost = 100;
    limits.load_g = 40000;
    const body::NavigationQuery query{*profile, limits, 250};
    CheckFilters(query);

    entt::registry registry;
    const auto e = Creature(registry);
    auto& source = Bind(registry, e);
    source.profile = profile;
    registry.get<C::CreatureComponent>(e).wish_x = 2;
    auto& follower = registry.emplace<body::NavigationFollower>(e);
    follower.map = std::make_shared<const body::NavigationMap>(Course());
    follower.limits = limits;
    follower.current = kStart;
    follower.route = body::PlanRoute(query, *follower.map, kStart, kGoal);
    body::BodyRegistry bodies;
    auto actor = Actor();
    actor.legality = [](const body::LegalityQuery& q) {
        return q.tick == 1 ? body::LegalityVerdict::Wait() : body::LegalityVerdict::Start();
    };
    ASSERT_TRUE(bodies.Add(actor));
    auto& entry = bodies.entries().front();
    ASSERT_TRUE(ai::SubmitCreatureIntent(registry, e, entry));
    ASSERT_EQ(source.sealed.edges.size(), 1U);
    EXPECT_EQ(source.sealed.edges.front().verb, body::verbs::kJump);
    ASSERT_EQ(body::StepBodies(bodies, 1).status, body::StepStatus::Published);
    ASSERT_EQ(entry.ledger.state().ledger.queue.size(), 1U);

    SCOPED_TRACE("tick 2 owner 37 lost jump");
    follower.limits.jump_enabled = false;
    ASSERT_TRUE(ai::SubmitCreatureIntent(registry, e, entry));
    EXPECT_EQ(follower.replan, RouteReason::PolicyChanged);
    ASSERT_FALSE(follower.route.path.empty());
    EXPECT_EQ(follower.route.path.front().mode, TravelMode::Walk);
    EXPECT_EQ(follower.route.cost, 20U);
    EXPECT_EQ(follower.route.links.rejected, 1U);
    EXPECT_EQ(follower.requested_sequence, 0U);
    EXPECT_EQ(source.sealed.pace, 0U);
    EXPECT_TRUE(source.sealed.edges.empty());
    // A permissive host would start the old buffered edge without the
    // adapter's arrival check. The route itself never awards an action.
    const auto unchecked = entry.ledger.Resolve(actor.legality);
    ASSERT_EQ(unchecked.started.size(), 1U);
    EXPECT_EQ(unchecked.started.front().edge.verb, body::verbs::kJump);
    const auto result = body::StepBodies(bodies, 2);
    ASSERT_EQ(result.published.size(), 1U);
    const auto& settled = result.published.front();
    EXPECT_EQ(settled.state.action_id, 0U);
    EXPECT_TRUE(settled.contacts.empty());
    EXPECT_EQ(settled.stamina_cost, 0U);
    ASSERT_FALSE(entry.ledger.history().empty());
    const auto& terminal = entry.ledger.history().back();
    EXPECT_EQ(terminal.sequence, 1U);
    EXPECT_EQ(terminal.status, body::EdgeStatus::Refused);
    EXPECT_EQ(terminal.reason, body::EdgeReason::HostRefused);
    EXPECT_EQ(terminal.host_code, static_cast<std::uint8_t>(RouteReason::PolicyChanged));
}

} // namespace
