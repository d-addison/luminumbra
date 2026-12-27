#include "../support/BodyAimFixture.h"
#include "../support/GameSessionTestWorld.h"
#include "../support/IndexedSaveFixture.h"
#include "../support/PersistenceFileOps.h"

#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/body/GroundActions.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/body/TraversalAction.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/systems/PhysicsSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <stdexcept>
#include <utility>

namespace {
namespace P = Luminumbra::Persistence;
namespace W = Luminumbra::World;
namespace fs = std::filesystem;
using namespace luminumbra::body;
using namespace Luminumbra::TestSupport;
constexpr BodyKey kLocal{BodyKind::Avatar, 17, 7};
constexpr BodyKey kPeer{BodyKind::Avatar, 4, 3};

void Check(bool ok, const std::string& message) {
    if (!ok)
        throw std::runtime_error(message);
}

enum class Course {
    Ground,
    Traversal,
    Combat,
    Aim
};

std::shared_ptr<const BodyProfile> Compile(const RigGeometry& rig, Course course) {
    const auto digest = Sha256Hex("fixture/1800/150/350/actions2,3");
    const std::string motion = R"({"id":"motion.balanced","module":42,"api":{"major":1,"minor":0},
         "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
         "writes":["root","posture","gait","camera","cost"]},
         {"id":"stamina","module":9,"api":{"major":1,"minor":0},"phase":"cost"},)";
    const std::string features =
        course == Course::Traversal
            ?
            R"({"id":"traversal","module":51,"api":{"major":1,"minor":0},
        "state":{"schema":1,"bytes":114},"phase":"action","queries":64,"cost":300,
        "writes":["root","action","cost"],"verbs":["core.jump","core.traverse","core.cancel","module"]})"
            : motion +
                  (course == Course::Ground
                       ?
                       R"({"id":"ground.actions","module":5,"api":{"major":1,"minor":0},"phase":"action",
        "writes":["action","root","cost"],"verbs":["module","core.cancel"],"queries":8,"state":{"schema":1,"bytes":14}},
        {"id":"ground.slide","module":6,"api":{"major":1,"minor":0},"phase":"action","cost":100},
        {"id":"ground.dive","module":7,"api":{"major":1,"minor":0},"phase":"action","cost":200},
        {"id":"ground.dolphin","module":8,"api":{"major":1,"minor":0},"phase":"action","cost":300},
        {"id":"buoyancy","module":10,"api":{"major":1,"minor":0},"phase":"motion","writes":["additive"],"queries":1})"
                       :
                       R"({"id":"hands","module":19,"api":{"major":1,"minor":0},
        "phase":"constraint","state":{"schema":1,"bytes":28},"queries":16,"events":1,
        "sockets":["handle"],"capabilities":["item_use"],"writes":["constraint"],
        "verbs":["handling.grab","handling.throw","module"]},
        {"id":"injury","module":8,"api":{"major":1,"minor":0},"phase":"cost"},
        {"id":"melee","module":63,"api":{"major":1,"minor":0},"phase":"action",
        "state":{"schema":1,"bytes":274},"queries":16,"events":16,"writes":["constraint","cost"],
        "verbs":["handling.melee","handling.guard","module"]})");
    const std::string json = R"({"schema":"luminumbra.body_profile.v1","id":"resume","revision":1,
        "rig":{"plan":"biped","authority":")" +
                             digest + R"("},
        "physical":{"mass_g":80000,"media":["ground","water"],"materials":[1]},
        "features":[)" + features +
                             "]}";
    ProfileInputs inputs;
    inputs.profile = json;
    inputs.rig = &rig;
    inputs.rig_authority = digest;
    ProfileError error;
    std::shared_ptr<const BodyProfile> profile;
    if (!CompileBodyProfile(inputs, profile, error))
        throw std::runtime_error(error.rule + " " + error.message);
    return profile;
}

std::shared_ptr<ContinuationPlan> Plan(Course course, bool peer = false) {
    auto rig = aim_fixture::Rig();
    rig.capabilities |= kCapSwim;
    rig.actionPaths = {2, 3};
    auto plan = std::make_shared<ContinuationPlan>();
    plan->player = kLocal;
    if (peer)
        plan->avatars.push_back(kPeer);
    plan->profile = course == Course::Aim ? aim_fixture::Profile(rig) : Compile(rig, course);
    plan->item_digest = Sha256Hex("marker/grip0/2000/80000000");
    plan->module_digest = Sha256Hex(kBipedMovementPolicy);
    plan->policy_epoch = 1;
    Check(CompileShapeSet(rig, 0, plan->standing) == SweepFault::None, "shape");
    plan->geometry.push_back(aim_fixture::Box(1, {0, -500, 0}, {10000, 500, 10000}));
    return plan;
}

BodyState Standing(const ContinuationPlan& plan, BodyKey key = kLocal) {
    BodyState s;
    s.tick = 1;
    s.key = key;
    s.session_epoch = 2;
    s.control_epoch = 3;
    s.position_mm = {key == kPeer ? 4000 : 0, 8, 0};
    s.stamina = 9600;
    s.fatigue = 37;
    s.support.kind = SupportKind::Rigid;
    s.support.normal[1] = kQ15One;
    s.support.support_id = TargetDigest(plan.geometry.front().target);
    s.support.contact_age_ticks = 1;
    if (MotionPreset(*plan.profile))
        Check(WriteBiped(*plan.profile, {}, s), "biped");
    return s;
}

BodyEntry Entry(const ContinuationPlan& plan, const BodyState& s) {
    BodyEntry entry(s, plan.standing);
    entry.ledger = IntentLedger(s, plan.profile->verbs);
    return entry;
}

BodyIntentV1 Command(const BodyState& state) {
    BodyIntentV1 cmd;
    cmd.key = state.key;
    cmd.control_epoch = state.control_epoch;
    cmd.session_epoch = state.session_epoch;
    cmd.command_sequence = state.ledger.last_command_sequence + 1;
    cmd.tick = state.tick + 1;
    cmd.axes[1] = 12345;
    cmd.pace = 32767;
    return cmd;
}

struct Host {
    HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    fs::path dir = root.path() / "boundary";

    Host() {
        jobs.startup(1);
    }
    std::unique_ptr<GameSession> Open(const std::shared_ptr<ContinuationPlan>& plan,
                                      bool exact = true,
                                      bool live = false,
                                      bool regional = false) {
        auto session = std::make_unique<GameSession>(Luminumbra::world::OwnerContinuationOptions{
            .owner_continuation = exact, .body_plan = plan});
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        session->SetActiveRegionsEnabled(regional);
        Check(session->CreateTransientWorld("body", "1337", "default"),
              session->GetWorldOpenError());
        if (live)
            Check(session->TickSimulation(session->GetSimulationClock().fixed_dt()) == 1, "tick");
        return session;
    }
};

void Same(GameSession& a, GameSession& b) {
    EXPECT_EQ(a.GetSimulationTickCount(), b.GetSimulationTickCount());
    EXPECT_EQ(a.BodyContinuationIdentity(), b.BodyContinuationIdentity());
    EXPECT_EQ(a.BodyCustody(), b.BodyCustody());
    EXPECT_EQ(HashRegistry(a.BodyRoster()), HashRegistry(b.BodyRoster()));
    for (const auto& entry : a.BodyRoster().entries()) {
        const auto* other = b.BodyRoster().Find(entry.ledger.state().key);
        ASSERT_NE(other, nullptr);
        EXPECT_EQ(entry.ledger.state(), other->ledger.state());
        EXPECT_EQ(entry.ledger.pending_commands(), other->ledger.pending_commands());
        EXPECT_EQ(entry.pending, other->pending);
        EXPECT_EQ(entry.shapes, other->shapes);
    }
    EXPECT_EQ(a.GetActiveRegionLedger().next_persistent_id(),
              b.GetActiveRegionLedger().next_persistent_id());
    EXPECT_EQ(a.GetActiveRegionLedger().canonical_bytes(),
              b.GetActiveRegionLedger().canonical_bytes());
    EXPECT_EQ(SessionWorldSubHashes(a), SessionWorldSubHashes(b));
}

template<class Step>
void Reopen(Host& host, GameSession& source, GameSession& restored, Step step) {
    std::string before, after;
    ASSERT_TRUE(source.CaptureOwnerContinuation(before));
    ASSERT_TRUE(source.SaveWorldStateTo(host.dir, nullptr, true));
    EXPECT_FALSE(P::journal_pending(host.dir));
    ASSERT_TRUE(restored.LoadWorldStateFrom(host.dir)) << restored.GetWorldOpenError();
    ASSERT_TRUE(restored.CaptureOwnerContinuation(after));
    EXPECT_EQ(before, after);
    ASSERT_NO_FATAL_FAILURE(Same(source, restored));
    auto a = source.BodyRoster();
    auto b = restored.BodyRoster();
    auto left_held = source.BodyCustody();
    auto right_held = restored.BodyCustody();
    for (unsigned n = 0; n < 2; ++n) {
        auto left = step(a, left_held, source);
        auto right = step(b, right_held, restored);
        ASSERT_EQ(left.status, StepStatus::Published) << SweepFaultName(left.fault);
        ASSERT_EQ(right.status, StepStatus::Published) << SweepFaultName(right.fault);
        EXPECT_EQ(HashPublications(left.published), HashPublications(right.published));
        EXPECT_EQ(HashRegistry(a), HashRegistry(b));
        EXPECT_EQ(HashVisits(left.visits), HashVisits(right.visits));
        EXPECT_EQ(left_held, right_held);
    }
    EXPECT_FALSE(P::journal_pending(host.dir));
}

BodyStepResult
CombatStep(BodyRegistry& roster, const BodyProfile& profile, const GameSession& session) {
    const auto tick = roster.Find(kLocal)->ledger.next_tick();
    const auto less = [](const BodyKey& a, const BodyKey& b) {
        return CompareKeys(a, b) < 0;
    };
    std::map<BodyKey, MeleeClock, decltype(less)> clocks;
    for (auto& entry : roster.entries()) {
        const auto& state = entry.ledger.state();
        const auto& owners = session.BodyParticipants();
        const auto participant = std::find_if(
            owners.begin(), owners.end(), [&](const auto& p) { return p.key == state.key; });
        auto& clock = clocks[state.key];
        Check(participant != owners.end() &&
                  clock.Begin(
                      profile, state, {200, 500, {1, 2, 3}, {5, 4, 3, 2, 1}}, participant->load),
              "melee clock");
        entry.legality = [clock](const auto& query) {
            return clock.Legal(query);
        };
    }
    StepHooks hooks;
    hooks.decide_modules = [&](const DecideInput& in, BodyState& proposal, Decision& out) {
        auto& clock = clocks.at(in.key);
        HandState hands;
        Check(clock.Decide(in.resolved), "melee resolve");
        Check(BodyHands::Read(profile, in.previous, hands), "read hands");
        hands.AdvanceCharge();
        out = DefaultDecision(in);
        return WriteMelee(profile, clock.state, proposal) &&
                       BodyHands::Write(profile, hands, proposal)
                   ? SweepFault::None
                   : SweepFault::BadShape;
    };
    return StepBodies(roster, tick, hooks);
}

void CombatBoundary(GameSession& source, const ContinuationPlan& plan, MeleePhase phase) {
    for (auto key : {kPeer, kLocal}) {
        auto s = Standing(plan, key);
        s.position_residual = {7, -5, 11};
        MeleeState melee;
        HandState hands;
        if (key == kLocal) {
            melee.phase = phase;
            melee.action = 1;
            melee.start = 1;
            melee.windup = 9;
            melee.release = 6;
            melee.recovery = 10;
            melee.spent = 200;
            melee.injured = 1;
            if (phase == MeleePhase::Release || phase == MeleePhase::Recovery) {
                ASSERT_TRUE(melee.Record({kPeer, 1}));
            }
            if (phase == MeleePhase::Reset)
                melee.cancel = 2;
            hands.object = aim_fixture::kItem;
            hands.grab = 3;
            hands.charge = 4;
            hands.ticks = 2;
            HeldContinuation held;
            held.object.key = hands.object;
            held.object.parent = key;
            held.object.grip = {0, {}, 2000, 80000000};
            held.object.type = aim_fixture::kType;
            held.retained.emplace(Luminumbra::world::GroundObject{
                47, aim_fixture::kType, 150, 1350, 600, 1, 0, 900, 42, 1});
            auto* allocator = source.GetRegistry()
                                  .ctx()
                                  .get<Luminumbra::simulation::PlantIdentitySource>()
                                  .ledger;
            ASSERT_TRUE(allocator->reserve_persistent_ids(held.object.key.id + 1));
            source.BodyCustody().push_back(held);
            s.ledger.receipt_cursor = 4;
            s.ledger.last_command_sequence = 1;
            BodyEdge queued;
            queued.sequence = 5;
            queued.verb_namespace = verbs::kHandling;
            queued.verb = verbs::kGuard;
            s.ledger.queue.push_back({queued, 1, 6, false});
        }
        ASSERT_TRUE(BodyHands::Write(*plan.profile, hands, s));
        ASSERT_TRUE(WriteMelee(*plan.profile, melee, s));
        auto entry = Entry(plan, s);
        if (key == kLocal)
            entry.pending.push_back({1, kPeer, {250, 0, -177}});
        ASSERT_EQ(entry.ledger.Admit(Command(s)).status, AdmitStatus::Accepted);
        const BodyLoad load{1500, 900, 0, key == kLocal, false};
        ASSERT_TRUE(source.AddBodyParticipant(std::move(entry), entt::null, load));
    }
}

TEST(PlayerBodyContinuation, Reopen) {
    Host host;
    const auto plan = Plan(Course::Combat, true);
    for (auto phase :
         {MeleePhase::Windup, MeleePhase::Release, MeleePhase::Recovery, MeleePhase::Reset}) {
        SCOPED_TRACE(static_cast<int>(phase));
        auto live = host.Open(plan, true, true);
        auto restored = host.Open(plan);
        ASSERT_NO_FATAL_FAILURE(CombatBoundary(*live, *plan, phase));
        const auto& s = live->BodyRoster().Find(kLocal)->ledger.state();
        std::vector<W::PlayerAvatar> avatars{
            W::ProjectBodyAvatar(0, live->BodyRoster().Find(kPeer)->ledger.state())};
        live->ConfigureOwnerContinuation(avatars, 1, false, false);
        ASSERT_NO_FATAL_FAILURE(Reopen(
            host, *live, *restored, [&](BodyRegistry& roster, auto&, const GameSession& session) {
                return CombatStep(roster, *plan->profile, session);
            }));
        EXPECT_EQ(restored->BodyRoster().entries().front().ledger.state().key, kLocal);
        EXPECT_EQ(restored->BodyParticipants().front().load, live->BodyParticipants().back().load);
        EXPECT_EQ(live->BodyRoster().entries().front().ledger.state().key, kPeer);
        if (phase != MeleePhase::Release)
            continue;
        const auto* group = restored->RestoredOwnerContinuation();
        ASSERT_NE(group, nullptr);
        ASSERT_EQ(group->avatars.size(), 1u);
        W::PlayerAvatar projection;
        std::size_t index = 42;
        auto bad = group->avatars.front();
        ++bad.avatar.player_id;
        EXPECT_FALSE(restored->RestoreAvatarOwner(bad, projection, index));
        EXPECT_EQ(index, 42u);
        EXPECT_TRUE(restored->RestoreAvatarOwner(group->avatars.front(), projection, index));
        EXPECT_EQ(index, 0u);
        EXPECT_EQ(projection.position, avatars.front().position);
        const auto& entry = *restored->BodyRoster().Find(kLocal);
        EXPECT_EQ(entry.ledger.state().support, s.support) << "support";
        EXPECT_EQ(entry.pending.size(), 1u) << "pending impulse";
        EXPECT_EQ(entry.ledger.pending_commands().size(), 1u);
        EXPECT_EQ(entry.ledger.state().ledger.queue.size(), 1u);
        MeleeState melee;
        ASSERT_TRUE(ReadMelee(*plan->profile, entry.ledger.state(), melee));
        EXPECT_TRUE(melee.Contains({kPeer, 1})) << "hit ledger";

        EXPECT_EQ(restored->BodyCustody().size(), 1u) << "shared owner";
        auto joining = std::make_shared<ContinuationPlan>(*plan);
        joining->join_epoch = 6;
        auto network = host.Open(joining);
        ASSERT_TRUE(network->LoadWorldStateFrom(host.dir)) << network->GetWorldOpenError();
        const auto& ledger = network->BodyRoster().Find(kLocal)->ledger;
        EXPECT_EQ(ledger.state().session_epoch, 6u);
        EXPECT_TRUE(ledger.pending_commands().empty());
        EXPECT_TRUE(ledger.history().empty());
        EXPECT_TRUE(ledger.state().ledger.queue.empty());
        EXPECT_EQ(network->BodyCustody(), live->BodyCustody());
        joining->join_epoch = s.session_epoch;
        auto stale = host.Open(joining);
        EXPECT_FALSE(stale->LoadWorldStateFrom(host.dir));
        EXPECT_TRUE(stale->BodyRoster().empty());
    }
}

BodyStepResult GroundStep(const ContinuationPlan& plan, BodyRegistry& roster, SurfaceMode mode) {
    auto& entry = *roster.Find(kLocal);
    const auto tick = entry.ledger.next_tick();
    const CollisionLease lease{100 + tick, tick, 7, 44};
    MediumView medium;
    medium.valid = true;
    medium.generation = lease.generation;
    medium.tick = tick;
    medium.edit_revision = lease.edit_revision;
    medium.count = 1;
    medium.samples_taken = 2;
    medium.samples[0].token = 0;
    medium.samples[0].water = {FieldStatus::Present,
                               mode == SurfaceMode::Swim   ? 2.1f
                               : mode == SurfaceMode::Wade ? 0.45f
                                                           : -5.0f,
                               {}};
    medium.content_hash = HashMedium(medium);
    BipedStances stances;
    Check(CompileStances(aim_fixture::Rig(), stances) == SweepFault::None, "stances");
    CandidateSet scene;
    WorkBudget work;
    for (const auto& box : plan.geometry)
        Check(AddCandidate(scene, box, work) == SweepFault::None, "ground");
    FinalizeCandidates(scene);
    GroundActions action{{*plan.profile, stances, {}}, entry, scene, work};
    Check(action.Prepare(medium, lease, 0) == SweepFault::None, "prepare");
    entry.legality = [&](const auto& q) {
        return action.Legal(q);
    };
    StepHooks hooks;
    hooks.decide_modules = [&](const auto& in, auto& state, auto& out) {
        return action.Decide(in, state, out);
    };
    hooks.candidates = [&](auto, const auto& state, auto& set, auto& budget) {
        return action.Candidates(state, set, budget);
    };
    hooks.posture = [&](const auto& in, auto& state, auto& shapes, const auto& set, auto& budget) {
        return action.Posture(in, state, shapes, set, budget);
    };
    auto step = StepBodies(roster, tick, hooks);
    entry.legality = {};
    return step;
}

// A dedicated host reads the ground only after its world has loaded, so the
// scene rules run there and must stay as strict as for a sealed fixture.
TEST(PlayerBodyContinuation, HostScene) {
    auto plan = Plan(Course::Ground);
    const auto geometry = std::exchange(plan->geometry, {});
    const auto open = ContinuationModuleDigest(*plan);
    plan->host_checks_scene = true;
    EXPECT_NE(ContinuationModuleDigest(*plan), open);
    plan->geometry = geometry;
    auto state = Standing(*plan);
    state.modules.insert(state.modules.begin(), {5, 1, std::vector<std::uint8_t>(kGroundBytes)});
    plan->geometry.clear();
    const auto check = [&](const BodyState& saved, std::span<const SweepCandidate> scene) {
        BodyRegistry roster;
        Check(roster.Add(Entry(*plan, saved)), "roster");
        std::string error;
        return CheckBodyScene(*plan, roster, saved.key, scene, error) ? std::string("ok") : error;
    };
    EXPECT_EQ(check(state, geometry), "ok");
    EXPECT_EQ(check(state, {}), "Missing body support.");
    auto wall = geometry;
    wall.push_back(aim_fixture::Box(2, {0, 900, 0}, {200, 200, 200}));
    EXPECT_EQ(check(state, wall), kBlockedClearance);
    state.support.support_id ^= 1;
    EXPECT_EQ(check(state, geometry), "Missing body support.");
}

TEST(PlayerBodyContinuation, SoloOwner) {
    Host host;
    const auto plan = Plan(Course::Ground);
    auto live = host.Open(plan, true, true);
    auto state = Standing(*plan);
    state.modules.insert(state.modules.begin(), {5, 1, std::vector<std::uint8_t>(kGroundBytes)});
    ASSERT_TRUE(live->AddBodyParticipant(Entry(*plan, state)));
    W::PhysicsOwnerState owner;
    ASSERT_TRUE(live->CapturePlayerOwner(owner));
    auto restored = host.Open(plan, true, true);
    auto wrong_precision = owner;
    wrong_precision.bytes[2] ^= 1;
    EXPECT_FALSE(restored->RestorePlayerOwner(wrong_precision));
    EXPECT_TRUE(restored->BodyRoster().empty());
    ASSERT_TRUE(restored->RestorePlayerOwner(owner));
    EXPECT_FALSE(restored->RestorePlayerOwner(owner));
    Same(*live, *restored);
}

TEST(PlayerBodyContinuation, GroundAndSurface) {
    Host host;
    const auto plan = Plan(Course::Ground);
    auto live = host.Open(plan, true, true);
    auto restored = host.Open(plan);
    for (const auto action : {GroundAction::None,
                              GroundAction::Slide,
                              GroundAction::Dive,
                              GroundAction::Dolphin,
                              GroundAction::Stumble,
                              GroundAction::Downed}) {
        for (auto mode :
             {SurfaceMode::Dry, SurfaceMode::Wade, SurfaceMode::Swim, SurfaceMode::Air}) {
            if (action != GroundAction::None && mode != SurfaceMode::Dry)
                continue;
            SCOPED_TRACE(static_cast<int>(action));
            SCOPED_TRACE(static_cast<int>(mode));
            auto state = Standing(*plan);
            state.medium = static_cast<std::uint8_t>(mode);
            if (mode == SurfaceMode::Air || mode == SurfaceMode::Swim) {
                state.support = {};
                state.position_mm[1] = 300;
            }
            ModuleSlice ground{5, 1, std::vector<std::uint8_t>(kGroundBytes)};
            if (action != GroundAction::None) {
                state.action_id = static_cast<std::uint32_t>(action);
                state.action_phase = 1;
                state.action_start_tick = 1;
                if (action == GroundAction::Slide || Diving(action))
                    ground.bytes[0] = 1;
                if (Diving(action)) {
                    ground.bytes[6] = 255;
                    ground.bytes[7] = 127;
                }
            }
            if (mode == SurfaceMode::Wade)
                ground.bytes[9] = 1;
            state.modules.insert(state.modules.begin(), ground);
            ASSERT_TRUE(live->AddBodyParticipant(Entry(*plan, state)));
            ASSERT_NO_FATAL_FAILURE(Reopen(
                host, *live, *restored, [&](BodyRegistry& roster, auto&, const GameSession&) {
                    return GroundStep(*plan, roster, mode);
                }));
            ASSERT_TRUE(live->RemoveBodyParticipant(kLocal));
        }
    }
}

BodyStepResult PathStep(const ContinuationPlan& plan, BodyRegistry& roster) {
    auto& entry = *roster.Find(kLocal);
    auto action = std::make_shared<TraversalAction>(51);
    GraphError error;
    FeatureRegistry graph;
    auto rig = aim_fixture::Rig();
    rig.actionPaths = {2, 3};
    rig.capabilities |= kCapSwim;
    if (!graph.Bind(action, error) || !graph.Compile(plan.profile, rig, {}, error))
        throw std::runtime_error(error.message);
    CandidateSet scene;
    WorkBudget budget;
    for (const auto& box : plan.geometry)
        Check(AddCandidate(scene, box, budget) == SweepFault::None, "path gather");
    FinalizeCandidates(scene);
    const TraversalView view{*plan.profile, scene, plan.descriptors, {.reach_mm = 650}};
    Check(action->Begin(view, entry) == SweepFault::None, "path begin");
    entry.legality = [&](const auto& q) {
        return action->Legal(q);
    };
    StepHooks hooks;
    hooks.decide_modules = [&](const auto& in, auto& state, auto& out) {
        return action->Decide(in, state, out, graph);
    };
    hooks.candidates = [&](const auto&, const auto&, auto& out, auto& work) {
        return action->Gather(out, work);
    };
    hooks.posture = [&](const auto& in, auto& state, auto&, const auto&, auto& work) {
        return action->Finish(in, state, work);
    };
    const auto result = StepBodies(roster, entry.ledger.next_tick(), hooks);
    entry.legality = {};
    return result;
}

TEST(PlayerBodyContinuation, Paths) {
    Host host;
    for (auto path : {Traversal::Jump,
                      Traversal::Vault,
                      Traversal::Mantle,
                      Traversal::Ladder,
                      Traversal::Climb}) {
        SCOPED_TRACE(static_cast<int>(path));
        const auto plan = Plan(Course::Traversal);
        auto state = Standing(*plan);
        state.tick = 0;
        state.stamina = 10000;
        state.position_mm[1] = 0;
        // Traversal entry respects facing; the ledges below sit on negative Z.
        state.yaw = kYawUnitsPerTurn / 2;
        state.modules.push_back({51, 1, std::vector<std::uint8_t>(kTraversalBytes)});
        const bool ladder = path == Traversal::Ladder;
        const int height = path == Traversal::Vault || ladder ? 400 : 1200;
        const int depth = path == Traversal::Vault ? 100 : 300;
        if (path != Traversal::Jump) {
            plan->geometry.push_back(
                aim_fixture::Box(2, {0, height - 1000, -400 - depth}, {500, 1000, depth}));
            plan->descriptors.push_back(
                {luminumbra::body::detail::SolidId({2, 1, 0}, ladder ? 4 : 2),
                 ladder ? TraversalTag::Ladder : TraversalTag::Ledge});
        }
        auto entry = Entry(*plan, state);
        auto cmd = Command(state);
        cmd.axes = {};
        if (path == Traversal::Climb)
            cmd.axes[static_cast<std::size_t>(BodyAxis::Vertical)] = kAxisMax;
        BodyEdge edge;
        edge.sequence = 1;
        edge.verb_namespace = path == Traversal::Jump ? verbs::kCore : verbs::kModule;
        edge.verb = path == Traversal::Jump ? verbs::kJump : static_cast<std::uint8_t>(path);
        edge.module = path == Traversal::Jump ? 0 : 51;
        cmd.edges.push_back(edge);
        ASSERT_EQ(entry.ledger.Admit(cmd).status, AdmitStatus::Accepted);
        auto live = host.Open(plan, true, true);
        auto restored = host.Open(plan);
        ASSERT_TRUE(live->AddBodyParticipant(std::move(entry)));
        ASSERT_EQ(PathStep(*plan, live->BodyRoster()).status, StepStatus::Published);
        const auto& committed = live->BodyRoster().Find(kLocal)->ledger.state();
        if (path == Traversal::Jump) {
            EXPECT_GT(committed.velocity_mm_s[1], 0);
        } else {
            ASSERT_EQ(committed.action_id, 1u);
        }
        ASSERT_NO_FATAL_FAILURE(
            Reopen(host, *live, *restored, [&](BodyRegistry& roster, auto&, const GameSession&) {
                return PathStep(*plan, roster);
            }));
    }
}

TEST(PlayerBodyContinuation, GripAndAim) {
    Host host;
    aim_fixture::Course course;
    const auto plan = Plan(Course::Aim);
    plan->profile = course.profile;
    plan->geometry = course.world;
    auto live = host.Open(plan, true, true);
    auto reverse = std::make_shared<ContinuationPlan>(*plan);
    std::reverse(reverse->geometry.begin(), reverse->geometry.end());
    auto restored = host.Open(reverse);
    auto state = Standing(*plan);
    state.tick = 0;
    state.modules.clear();
    state.position_mm[1] = 0;
    auto actor = Entry(*plan, state);
    auto command = Command(state);
    command.held = kHeldAim;
    auto grab = aim_fixture::Use();
    grab.sequence = 1;
    grab.verb = verbs::kGrab;
    grab.target = aim_fixture::kItem;
    command.edges.push_back(grab);
    ASSERT_EQ(actor.ledger.Admit(command).status, AdmitStatus::Accepted);
    ASSERT_TRUE(live->AddBodyParticipant(std::move(actor)));
    const AimRequest request{kLocal, false, {}};
    const AimInputs aim{
        *course.compiled, aim_fixture::kSeed, {&request, 1}, false, course.policy.mode, {}};
    course.inputs.obstacles = course.world;
    const auto step = [&](BodyRegistry& roster, luminumbra::game::BodyCustody& custody) {
        return luminumbra::game::StepItemAim(roster,
                                             roster.Find(kLocal)->ledger.next_tick(),
                                             course.inputs,
                                             custody,
                                             course.report,
                                             aim,
                                             course.samples);
    };
    ASSERT_EQ(step(live->BodyRoster(), course.custody).status, StepStatus::Published);
    ASSERT_EQ(course.custody.retained.size(), 1u);
    auto* allocator =
        live->GetRegistry().ctx().get<Luminumbra::simulation::PlantIdentitySource>().ledger;
    ASSERT_TRUE(allocator->reserve_persistent_ids(aim_fixture::kItem.id + 1));
    live->BodyCustody().push_back(
        {course.custody.objects.front(), course.custody.retained.begin()->second});
    auto& entry = *live->BodyRoster().Find(kLocal);
    AimState ads;
    ASSERT_TRUE(ReadAim(*plan->profile, entry.ledger.state(), ads));
    EXPECT_GT(ads.phase, 0);
    ASSERT_EQ(entry.ledger.Admit(Command(entry.ledger.state())).status, AdmitStatus::Accepted);
    Reopen(host, *live, *restored, [&](BodyRegistry& roster, auto& held, const GameSession&) {
        luminumbra::game::BodyCustody custody;
        const auto& item = held.at(0);
        custody.objects.push_back(item.object);
        if (!item.retained.has_value())
            throw std::runtime_error("missing retained item");
        custody.retained.emplace(item.object.key.id, *item.retained);
        auto result = step(roster, custody);
        held.at(0).object = custody.objects.at(0);
        return result;
    });
}

auto Files(const fs::path& dir) {
    std::map<fs::path, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator(dir))
        if (entry.is_regular_file())
            files.emplace(entry.path(), ReadClockTestFile(entry.path()));
    return files;
}

TEST(PlayerBodyContinuation, Refusal) {
    Host host;
    const auto plan = Plan(Course::Combat, true);
    auto live = host.Open(plan, true, true);
    ASSERT_NO_FATAL_FAILURE(CombatBoundary(*live, *plan, MeleePhase::Release));
    ASSERT_TRUE(live->SaveWorldStateTo(host.dir, nullptr, true));
    const auto disk = Files(host.dir);
    const auto world = SessionWorldSubHashes(*live);
    const auto original = HashRegistry(live->BodyRoster());
    const auto allocator = live->GetActiveRegionLedger().next_persistent_id();
    const auto controls = live->BodyRoster().Find(kLocal)->ledger.pending_commands();
    auto saved = live->BodyRoster();
    auto held = live->BodyCustody();
    for (int i = 0; i < 5; ++i) {
        SCOPED_TRACE(i);
        if (i == 0) {
            ASSERT_TRUE(live->BodyRoster().Remove(kLocal));
        }
        if (i == 1) {
            ASSERT_TRUE(live->BodyRoster().Remove(kPeer));
        }
        if (i == 2)
            live->BodyCustody().clear();
        if (i == 3) {
            auto& actor = *live->BodyRoster().Find(kLocal);
            auto bad = actor.ledger.state();
            ++bad.support.support_id;
            actor.ledger = IntentLedger(bad, plan->profile->verbs);
        }
        if (i == 4) {
            auto& item = live->BodyCustody().front();
            item.object.key.id = allocator;
            if (!item.retained.has_value())
                FAIL() << "missing retained item";
            item.retained->id = allocator;
        }
        std::string output = "prior";
        EXPECT_FALSE(live->CaptureOwnerContinuation(output)) << "exact capture";

        EXPECT_EQ(output, "prior");
        EXPECT_FALSE(live->SaveWorldStateTo(host.dir, nullptr, true))
            << "exact capture must refuse";
        EXPECT_EQ(Files(host.dir), disk);
        EXPECT_FALSE(P::journal_pending(host.dir));
        live->BodyRoster() = saved;
        live->BodyCustody() = held;
    }
    // Force a different metadata payload so the clean-save fast path cannot skip it.
    live->SetOwnerContinuationAnchor({2, 3, 4}, {4, 5, 6}, 1);
    std::string pending;
    ASSERT_TRUE(live->CaptureOwnerContinuation(pending));
    static bool injected = false;
    injected = false;
    P::detail::set_file_publication_hook_for_testing([](const fs::path& path, bool removing) {
        if (!injected && !removing && path.filename() == "world_info.json") {
            injected = true;
            return false;
        }
        return true;
    });
    const bool written = live->SaveWorldStateTo(host.dir, nullptr, true);
    P::detail::set_file_publication_hook_for_testing(nullptr);
    ASSERT_TRUE(injected);
    EXPECT_FALSE(written) << "exact write";

    EXPECT_EQ(Files(host.dir), disk);
    EXPECT_FALSE(P::journal_pending(host.dir));
    std::string after_failure;
    ASSERT_TRUE(live->CaptureOwnerContinuation(after_failure));
    EXPECT_EQ(after_failure, pending);
    EXPECT_EQ(original, HashRegistry(live->BodyRoster()));
    EXPECT_EQ(world, SessionWorldSubHashes(*live));
    EXPECT_EQ(controls, live->BodyRoster().Find(kLocal)->ledger.pending_commands());
    for (int i = 0; i < 6; ++i) {
        auto different = std::make_shared<ContinuationPlan>(*plan);
        // A save made while the body obeyed the earlier movement rules, which a
        // crouching or crawling body would carry on at its old speed.
        if (i == 5)
            different->module_digest = Sha256Hex("biped/1");
        if (i == 0)
            ++different->player.generation;
        if (i == 1)
            ++different->policy_epoch;
        if (i == 2)
            different->geometry.clear();
        if (i == 3)
            different->geometry.push_back(aim_fixture::Box(9, {0, 900, 0}, {400, 900, 400}));
        auto target = host.Open(i == 4 ? nullptr : different, true, true);
        ASSERT_NO_FATAL_FAILURE(CombatBoundary(*target, *plan, MeleePhase::Release));
        const auto revision = target->WorldRevision();
        EXPECT_FALSE(target->LoadWorldStateFrom(host.dir));
        EXPECT_EQ(target->WorldRevision(), revision);
        EXPECT_EQ(target->BodyRoster().Find(kLocal)->ledger.pending_commands(), controls);
        EXPECT_EQ(HashRegistry(target->BodyRoster()), original);
        EXPECT_EQ(target->GetActiveRegionLedger().next_persistent_id(), allocator);
        EXPECT_EQ(SessionWorldSubHashes(*target), world);
        EXPECT_EQ(Files(host.dir), disk);
        EXPECT_FALSE(P::journal_pending(host.dir));
    }
}

TEST(PlayerBodyContinuation, SpawnAndPreparedWorld) {
    Host host;
    auto plan = Plan(Course::Ground);
    auto live = host.Open(plan, false, true);
    auto state = Standing(*plan);
    state.position_mm[0] = 1234;
    state.posture = 1;
    state.modules.insert(state.modules.begin(), {5, 1, std::vector<std::uint8_t>(kGroundBytes)});
    ASSERT_TRUE(live->AddBodyParticipant(Entry(*plan, state)));
    ASSERT_TRUE(live->SaveWorldStateTo(host.dir, nullptr, true));
    auto restored = host.Open(plan);
    auto prepared =
        GameSession::PrepareWorldState(restored->CaptureWorldPreparationOptions(), host.dir);
    ASSERT_TRUE(restored->AdoptPreparedWorld(prepared)) << restored->GetWorldOpenError();
    const auto& idle = restored->BodyRoster().Find(kLocal)->ledger.state();
    EXPECT_EQ(idle.position_mm, state.position_mm);
    EXPECT_EQ(idle.posture, 0u);
    EXPECT_EQ(idle.action_id, 0u);
    EXPECT_EQ(idle.stamina, 10000u);
    EXPECT_EQ(restored->RestoredOwnerContinuation(), nullptr);
    const auto disk = Files(host.dir);
    live->BodyCustody().emplace_back();
    EXPECT_FALSE(live->SaveWorldStateTo(host.dir, nullptr, true));
    EXPECT_EQ(Files(host.dir), disk);
    auto blocked = std::make_shared<ContinuationPlan>(*plan);
    blocked->geometry.push_back(aim_fixture::Box(4, {1234, 1500, 0}, {300, 200, 300}));
    auto denied = host.Open(blocked);
    EXPECT_FALSE(denied->LoadWorldStateFrom(host.dir));
    EXPECT_TRUE(denied->BodyRoster().empty());
    auto invalid = std::make_shared<ContinuationPlan>(*plan);
    invalid->item_digest.clear();
    auto rejected = host.Open(invalid);
    EXPECT_FALSE(rejected->LoadWorldStateFrom(host.dir));
    EXPECT_TRUE(rejected->BodyRoster().empty());
    EXPECT_EQ(Files(host.dir), disk);
    auto camera_plan = std::make_shared<ContinuationPlan>(*plan);
    camera_plan->noclip = true;
    auto camera = host.Open(camera_plan, false, true);
    ASSERT_TRUE(camera->AddBodyParticipant(Entry(*camera_plan, state)));
    camera->SetSpawnPoint({2.0f, 3.71f, 1.0f});
    const auto camera_dir = host.root.path() / "camera";
    ASSERT_TRUE(camera->SaveWorldStateTo(camera_dir, nullptr, true));
    const auto metadata = nlohmann::json::parse(ReadClockTestFile(camera_dir / "world_info.json"));
    EXPECT_FLOAT_EQ(metadata.at("spawnPoint").at("y").get<float>(), 3.71f);
}

TEST(PlayerBodyContinuation, FullWorld) {
    Host host;
    const auto plan = Plan(Course::Ground);
    const Luminumbra::world::OwnerContinuationOptions options{.owner_continuation = true,
                                                              .body_plan = plan};
    GameSession live(options);
    live.SetRootPath(host.root.root_string());
    live.SetJobSystem(&host.jobs);
    live.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(live.CreateWorld("exact", "1337", "default")) << live.GetWorldOpenError();
    const auto id = live.GetMetadata().worldId;
    auto state = Standing(*plan);
    state.tick = 0;
    state.modules.clear();
    ASSERT_TRUE(live.AddBodyParticipant(Entry(*plan, state)));
    ASSERT_TRUE(live.SaveWorldState());
    GameSession restored(options);
    restored.SetRootPath(host.root.root_string());
    restored.SetJobSystem(&host.jobs);
    restored.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(restored.LoadWorld(id)) << restored.GetWorldOpenError();
    EXPECT_NE(restored.RestoredOwnerContinuation(), nullptr);
    EXPECT_EQ(restored.BodyRoster().Find(kLocal)->ledger.state(), state);
    EXPECT_FALSE(P::journal_pending(live.GetWorldSaveDir()));
    Same(live, restored);
    for (int n = 0; n < 2; ++n) {
        ASSERT_EQ(live.TickSimulation(live.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_EQ(restored.TickSimulation(restored.GetSimulationClock().fixed_dt()), 1u);
        EXPECT_EQ(live.LastBodyStep().status, restored.LastBodyStep().status);
        EXPECT_EQ(HashPublications(live.LastBodyStep().published),
                  HashPublications(restored.LastBodyStep().published));
        Same(live, restored);
        EXPECT_FALSE(P::journal_pending(live.GetWorldSaveDir()));
    }
    const auto dir = live.GetWorldSaveDir();
    const auto original = HashRegistry(restored.BodyRoster());
    const auto rev = restored.WorldRevision();
    const auto* physics = restored.GetPhysicsSystem();
    auto metadata = nlohmann::json::parse(ReadClockTestFile(dir / "world_info.json"));
    const auto saved = nlohmann::json::parse(metadata.at("owner_continuation").get<std::string>());
    // A save without its local player is a headless one: this session must not
    // open it and lose the player.
    const std::array<std::pair<const char*, nlohmann::json>, 2> damage{
        {{"version", 99}, {"player", nullptr}}};
    for (const auto& [field, value] : damage) {
        SCOPED_TRACE(field);
        auto envelope = saved;
        envelope[field] = value;
        metadata["owner_continuation"] = envelope.dump();
        ASSERT_TRUE(
            Luminumbra::Test::WriteIndexedSingleton(dir, "world_info.json", metadata.dump()));
        const auto damaged = Files(dir);
        EXPECT_FALSE(restored.LoadWorld(id));
        EXPECT_FALSE(restored.LoadWorldStateFrom(dir));
        const auto prepared =
            GameSession::PrepareWorldLoad(restored.CaptureWorldPreparationOptions(), id);
        EXPECT_FALSE(restored.AdoptPreparedWorld(prepared));
        EXPECT_EQ(restored.WorldRevision(), rev);
        EXPECT_EQ(restored.GetPhysicsSystem(), physics);
        EXPECT_EQ(HashRegistry(restored.BodyRoster()), original);
        EXPECT_EQ(Files(dir), damaged);
        EXPECT_FALSE(P::journal_pending(dir));
    }
}
} // namespace
