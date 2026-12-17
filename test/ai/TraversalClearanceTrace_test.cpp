#include "luminumbra_common/body/TraversalAdmission.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>

namespace {
using namespace luminumbra::body;

struct ApproachCourse {
    BodyState state;
    BodyProfile profile;
    SweepShapeSet shapes;
    CandidateSet scene;
    std::vector<TraversalDescriptor> descriptors;
    WorkBudget budget;
    BodyEdge edge;
    TraversalView view{profile, scene, {}, {.reach_mm = 600}};

    explicit ApproachCourse(bool far = true) {
        state.key = {BodyKind::Avatar, 17, 1};
        state.yaw = kYawUnitsPerTurn / 2;
        state.stamina = 10000;
        state.support.kind = SupportKind::Rigid;
        profile.physical = {1800, 150, 350, 80000, kMediumGround, {1}};
        profile.capabilities = kCapBipedGait;
        auto& feature = profile.features.emplace_back();
        feature.id = "traversal";
        feature.module = 51;
        feature.module_verbs = true;
        feature.cost = 300;
        feature.queries = 64;
        shapes.count = 1;
        shapes.shapes[0] = {0, 0, {0, 150, 0}, {0, 1650, 0}, 150};
        edge.verb_namespace = verbs::kCore;
        edge.verb = verbs::kTraverse;
        edge.sequence = 1;
        Box(1, {0, -200, far ? 0 : 1000}, {5000, 200, far ? 5000 : 1200});
    }

    void Box(std::uint32_t id, Vec3i at, Vec3i half) {
        SweepCandidate c;
        c.target.kind = c.kind = CandidateKind::Box;
        c.priority = Obstruction::Solid;
        c.target.geometry = detail::SolidId({id, 1, 0}, 0);
        c.origin_mm = {at.x, at.y, at.z};
        c.half_mm = half;
        if (AddCandidate(scene, c, budget) != SweepFault::None)
            throw std::runtime_error("fixture overflow");
    }

    void Ledge(int height, int distance = 400, int x = 0, std::uint32_t id = 2) {
        const int depth = height > 1000 ? 300 : 100;
        const int center = distance < 0 ? -distance + depth : -distance - depth;
        Box(id, {x, height - 200, center}, {180, 200, depth});
        descriptors.push_back({detail::SolidId({id, 1, 0}, 2), TraversalTag::Ledge});
    }

    TraversalAdmission Query() {
        view.descriptors = descriptors;
        FinalizeCandidates(scene);
        return AdmitTraversal(view, state, shapes, edge, 0, budget);
    }

    void Select(Traversal kind) {
        edge.verb_namespace = verbs::kModule;
        edge.verb = static_cast<std::uint8_t>(kind);
        edge.module = 51;
    }
};

void CheckDebits() {
    ApproachCourse cost;
    cost.Ledge(800);
    cost.Select(Traversal::Vault);
    const auto funded = cost.Query();
    EXPECT_EQ(funded.debit, 800);
    // One hand cast, one endpoint pose and all twelve swept chords.
    EXPECT_EQ(cost.budget.casts, (WorkCounter{14, 14, 0, 14}));
    EXPECT_EQ(cost.budget.probes, (WorkCounter{2, 2, 0, 2}));
    cost.state.stamina = 799;
    EXPECT_EQ(cost.Query().reason, RouteReason::Stamina);
    cost.state.stamina = 800;
    const auto vault = cost.Query();
    EXPECT_EQ(vault.debit, 800);
    EXPECT_EQ(cost.state.stamina, 800);
    cost.Select(Traversal::Mantle);
    EXPECT_EQ(cost.Query().reason, RouteReason::Step);
    cost.edge = {};
    cost.edge.verb_namespace = verbs::kCore;
    cost.edge.verb = verbs::kJump;
    cost.edge.sequence = 2;
    cost.state.stamina = 299;
    EXPECT_EQ(cost.Query().reason, RouteReason::Stamina);
    cost.state.stamina = 300;
    const auto jump = cost.Query();
    EXPECT_EQ(jump.action, Traversal::Jump);
    EXPECT_EQ(jump.debit, 300);
    cost.view.limits.jump_enabled = false;
    EXPECT_EQ(cost.Query().reason, RouteReason::Disabled);
}

TEST(TraversalClearanceTrace, Facing) {
    for (const int sign : {-1, 1}) {
        for (const int box_yaw : {0, kYawUnitsPerTurn / 2}) {
            SCOPED_TRACE(testing::Message() << "direction " << sign << " box yaw " << box_yaw);
            ApproachCourse course;
            course.Ledge(800, -sign * 400);
            course.scene.items[1].yaw = box_yaw;
            course.edge.target = TraversalKey(course.descriptors.front().id);
            course.state.yaw = sign > 0 ? 0 : kYawUnitsPerTurn / 2;
            const auto forward = course.Query();
            EXPECT_EQ(forward.reason, RouteReason::None);
            EXPECT_EQ(forward.landing, (Vec3i{0, 8, sign * 770}));
            EXPECT_EQ(forward.debit, 800);

            course.state.yaw = sign > 0 ? kYawUnitsPerTurn / 2 : 0;
            const auto behind = course.Query();
            EXPECT_EQ(behind.reason, RouteReason::Reach);
            EXPECT_EQ(behind.debit, 0);
            course.state.yaw = kYawUnitsPerTurn / 4;
            EXPECT_EQ(course.Query().reason, RouteReason::Reach);
        }
    }
    // A closer rear descriptor must not hide the legal forward choice.
    ApproachCourse choice;
    choice.state.yaw = 0;
    choice.Ledge(800, 350);
    choice.Ledge(800, -400, 0, 3);
    EXPECT_EQ(choice.Query().target.id, 3ULL << 32);
    std::reverse(choice.descriptors.begin(), choice.descriptors.end());
    EXPECT_EQ(choice.Query().target.id, 3ULL << 32);

    ApproachCourse east;
    east.state.yaw = kYawUnitsPerTurn / 4;
    east.Box(2, {500, 600, 0}, {180, 200, 100});
    east.scene.items[1].yaw = kYawUnitsPerTurn / 4;
    east.descriptors.push_back({detail::SolidId({2, 1, 0}, 2), TraversalTag::Ledge});
    EXPECT_EQ(east.Query().landing, (Vec3i{770, 8, 0}));
    east.state.yaw = 3 * kYawUnitsPerTurn / 4;
    EXPECT_EQ(east.Query().reason, RouteReason::Reach);
}

TEST(TraversalClearanceTrace, ArcClearance) {
    // The toe catches this shelf on the way up. Both the old vertical
    // lift and the hand probe at 800 mm pass clear of it.
    ApproachCourse course;
    course.Ledge(800);
    course.Box(3, {0, 725, -170}, {180, 20, 5});
    const auto blocked = course.Query();
    EXPECT_EQ(blocked.reason, RouteReason::Clearance);
    EXPECT_EQ(blocked.debit, 0);
}

TEST(TraversalClearanceTrace, Entry) {
    for (const int mm : {350, 351, 359, 360, 361, 999, 1000, 1001, 1002, 1799, 1800, 1801}) {
        SCOPED_TRACE(mm);
        ApproachCourse course;
        course.Ledge(mm);
        const auto entry = course.Query();
        EXPECT_EQ(entry.fault, SweepFault::None);
        if (mm < 360 || mm > 1800) {
            EXPECT_EQ(entry.reason, RouteReason::Step);
            continue;
        }
        EXPECT_EQ(entry.reason, RouteReason::None);
        EXPECT_EQ(entry.action, mm <= 1000 ? Traversal::Vault : Traversal::Mantle);
        EXPECT_EQ(entry.debit, mm <= 1000 ? 800 : 0);
        EXPECT_EQ(entry.landing.y, mm <= 1000 ? 8 : mm + 8);
        EXPECT_NE(entry.support, 0U);
    }
    ApproachCourse missing(false);
    missing.Ledge(800);
    missing.Select(Traversal::Vault);
    const auto no_landing = missing.Query();
    EXPECT_EQ(no_landing.reason, RouteReason::Support);
    EXPECT_EQ(no_landing.debit, 0);

    ApproachCourse reach;
    reach.Ledge(800, 600);
    reach.Select(Traversal::Vault);
    EXPECT_EQ(reach.Query().reason, RouteReason::None);
    reach.view.limits.reach_mm = 599;
    const auto overreach = reach.Query();
    EXPECT_EQ(overreach.reason, RouteReason::Reach);
    EXPECT_EQ(overreach.debit, 0);

    ApproachCourse roof;
    roof.Ledge(800);
    roof.Box(9, {0, 2200, 0}, {300, 50, 200});
    EXPECT_EQ(roof.Query().reason, RouteReason::Clearance);
    ApproachCourse blocked;
    blocked.Ledge(800);
    blocked.Box(9, {0, 900, -820}, {200, 300, 5});
    EXPECT_EQ(blocked.Query().reason, RouteReason::Clearance);

    CheckDebits();

    for (bool reverse : {false, true}) {
        ApproachCourse choice;
        choice.Ledge(800, 400, 300, 3);
        choice.Ledge(800, 400, -300, 2);
        if (reverse) {
            std::reverse(choice.descriptors.begin(), choice.descriptors.end());
            std::reverse(choice.scene.items.begin(), choice.scene.items.begin() + 3);
        }
        EXPECT_EQ(choice.Query().target.id, 2ULL << 32);
        choice.edge.target = BodyKey{BodyKind::Other, 3ULL << 32, 1};
        EXPECT_EQ(choice.Query().target.id, 3ULL << 32);
        choice.edge.target = BodyKey{BodyKind::Other, 3ULL << 32, 2};
        EXPECT_EQ(choice.Query().reason, RouteReason::Blocked);
    }
    ApproachCourse near;
    near.Ledge(800, 400, 300, 2);
    near.Ledge(800, 390, -300, 3);
    EXPECT_EQ(near.Query().target.id, 3ULL << 32);
    near.view.contextual = false;
    EXPECT_EQ(near.Query().reason, RouteReason::Disabled);
    near.Select(Traversal::Vault);
    EXPECT_EQ(near.Query().target.id, 3ULL << 32);
    near.view.free_hands = false;
    EXPECT_EQ(near.Query().reason, RouteReason::Disabled);
}

TEST(TraversalClearanceTrace, RouteAndWorkLimits) {
    ApproachCourse course;
    course.Ledge(800);
    const luminumbra::ai::NavGrid grid(2, 1, {1, 1});
    NavigationLink link;
    link.id = 5;
    link.to = {1, 0};
    link.mode = TravelMode::Traverse;
    link.clearance_mm = 1800;
    link.width_mm = 300;
    link.takeoff = link.landing = true;
    link.cost = 1;
    link.requires_sound_legs = true;
    course.view.grid = &grid;
    course.view.link = &link;
    EXPECT_EQ(course.Query().reason, RouteReason::None);
    link.stamina = 800;
    course.state.stamina = 799;
    EXPECT_EQ(course.Query().reason, RouteReason::Stamina);
    // The route cost was already paid at start, even if it used all stamina.
    course.state.stamina = 0;
    course.edge.target = TraversalKey(course.descriptors.front().id);
    const auto paid = AdmitTraversal(
        course.view, course.state, course.shapes, course.edge, 0, course.budget, Traversal::Vault);
    EXPECT_EQ(paid.reason, RouteReason::None);
    EXPECT_EQ(paid.debit, 0);
    course.state.stamina = 10000;
    course.view.limits.injured = true;
    EXPECT_EQ(course.Query().reason, RouteReason::Injury);
    course.view.limits.injured = false;
    link.clearance_mm = 1799;
    EXPECT_EQ(course.Query().reason, RouteReason::Clearance);
    link.clearance_mm = 1800;
    course.budget.begin_tick();
    ASSERT_TRUE(WorkBudget::take(course.budget.casts, kSweepCastBudget, 64));
    EXPECT_EQ(course.Query().fault, SweepFault::CastBudget);
    EXPECT_EQ(course.budget.casts, (WorkCounter{65, 64, 1, 64}));
    course.budget.begin_tick();
    ASSERT_TRUE(WorkBudget::take(course.budget.probes, kSweepProbeBudget, 16));
    EXPECT_EQ(course.Query().fault, SweepFault::ProbeBudget);
    EXPECT_EQ(course.budget.probes, (WorkCounter{17, 16, 1, 16}));
    course.budget.begin_tick();
    course.profile.features.front().queries = 6;
    ASSERT_TRUE(WorkBudget::take(course.budget.casts, kSweepCastBudget, 6));
    EXPECT_EQ(course.Query().fault, SweepFault::CastBudget);
    EXPECT_EQ(course.budget.casts, (WorkCounter{7, 6, 1, 64}));
    course.scene.fault = SweepFault::UnknownGeometry;
    EXPECT_EQ(course.Query().fault, SweepFault::UnknownGeometry);
}
} // namespace
