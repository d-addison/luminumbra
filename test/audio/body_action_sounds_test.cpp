// What hands, thrown objects and melee ask the sound engine for.
//
// Red: a transfer or blow is heard twice, at the wrong place or from the wrong material.

#include "audio/BodyActionSounds.h"
#include "luminumbra_common/body/HeldMotion.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/body/RoleContacts.h"
#include "luminumbra_common/world/LooseProps.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;
namespace body = luminumbra::body;

namespace {

const body::BodyKey kOwner{body::BodyKind::Avatar, 7, 1};
const body::BodyKey kJug{body::BodyKind::Other, 40, 1};

std::string Clay(const body::BodyKey&) {
    return "fired_clay";
}

body::CarryGraph With(bool held, bool flying, std::int32_t speed_mm_s = 0) {
    body::CarryObject jug;
    jug.key = kJug;
    if (held)
        jug.parent = kOwner;
    jug.pose.position_mm = {2'000, 1'000, 0};
    jug.in_flight = flying;
    jug.velocity_mm_s = {speed_mm_s, 0, 0};
    body::CarryGraph graph;
    graph.objects.push_back(jug);
    return graph;
}

body::CustodyReport Released(bool thrown) {
    body::CustodyEvent event;
    event.tick = 12;
    event.owner = kOwner;
    event.object = kJug;
    event.sequence = 3;
    event.destination.position_mm = {3'000, 0, 0};
    event.velocity_mm_s = {thrown ? 7'500 : 0, 0, 0};
    event.thrown = thrown;
    body::CustodyReport report;
    report.transfers.push_back(event);
    return report;
}

float Intensity(const WorldSound& sound) {
    return sound.state.parameters[static_cast<std::size_t>(SoundParameter::Intensity)];
}

body::MeleeState Swing(body::MeleePhase phase, std::uint32_t action) {
    body::MeleeState state;
    state.phase = phase;
    state.action = action;
    return state;
}

body::BodyImpact Blow(body::ContactLayer layer, body::Defense defense) {
    body::BodyImpact impact;
    impact.id.action.key = kOwner;
    impact.id.action.sequence = 5;
    impact.tick = 90;
    impact.contact.layer = layer;
    impact.contact.closing_mm_s = 6'000;
    impact.contact.hit.point_mm = {1'000, 1'500, 0};
    impact.defense = defense;
    return impact;
}

std::string FirstEvent(body::ContactLayer layer, body::Defense defense) {
    const auto sounds = ImpactSounds(Blow(layer, defense), {.weapon = "steel", .target = {}});
    return sounds.empty() ? "" : sounds.front().event;
}

} // namespace

TEST(BodyActionSounds, PickingUpIsHeardOnceAndNotOnFirstSight) {
    CustodySounds sounds;
    EXPECT_TRUE(sounds.Step(1, {}, With(false, false), Clay).empty());
    const auto up = sounds.Step(2, {}, With(true, false), Clay);
    ASSERT_EQ(up.size(), 1u);
    EXPECT_EQ(up[0].event, "item_pick_up");
    EXPECT_EQ(up[0].state.position, glm::vec3(2.0f, 1.0f, 0.0f));
    EXPECT_NE(up[0].event_id, 0u);
    EXPECT_TRUE(sounds.Step(3, {}, With(true, false), Clay).empty());

    CustodySounds late;
    EXPECT_TRUE(late.Step(1, {}, With(true, false), Clay).empty());
}

TEST(BodyActionSounds, PuttingDownSoundsOfTheObject) {
    CustodySounds sounds;
    (void)sounds.Step(11, {}, With(true, false), Clay);
    const auto down = sounds.Step(12, Released(false), With(false, false), Clay);
    ASSERT_EQ(down.size(), 2u);
    EXPECT_EQ(down[0].event, "item_put_down");
    EXPECT_EQ(down[1].contact, SurfaceContact::Impact);
    EXPECT_EQ(down[1].material, "fired_clay");
    EXPECT_EQ(down[1].state.position, glm::vec3(3.0f, 0.0f, 0.0f));
    EXPECT_NE(down[0].event_id, down[1].event_id);
}

TEST(BodyActionSounds, AThrowIsHeardAndSoIsTheLanding) {
    CustodySounds sounds;
    (void)sounds.Step(11, {}, With(true, false), Clay);
    const auto thrown = sounds.Step(12, Released(true), With(false, true, 7'500), Clay);
    ASSERT_EQ(thrown.size(), 1u);
    EXPECT_EQ(thrown[0].event, "item_throw");
    EXPECT_FLOAT_EQ(Intensity(thrown[0]), 0.5f);
    EXPECT_TRUE(sounds.Step(13, {}, With(false, true, 7'500), Clay).empty());
    const auto landed = sounds.Step(14, {}, With(false, false), Clay);
    ASSERT_EQ(landed.size(), 1u);
    EXPECT_EQ(landed[0].material, "fired_clay");
    EXPECT_FLOAT_EQ(Intensity(landed[0]), 0.5f);
    // Caught in the air: a hand took it, it hit nothing.
    (void)sounds.Step(15, {}, With(false, true, 7'500), Clay);
    const auto caught = sounds.Step(16, {}, With(true, false), Clay);
    ASSERT_EQ(caught.size(), 1u);
    EXPECT_EQ(caught[0].event, "item_pick_up");
}

TEST(BodyActionSounds, ASwingIsHeardWhenItIsReleased) {
    const auto windup = Swing(body::MeleePhase::Windup, 4);
    auto release = Swing(body::MeleePhase::Release, 4);
    EXPECT_TRUE(SwingSounds(kOwner, {}, windup, {}).empty());
    const auto light = SwingSounds(kOwner, windup, release, {});
    ASSERT_EQ(light.size(), 1u);
    EXPECT_EQ(light[0].event, "melee_swing_light");
    EXPECT_TRUE(SwingSounds(kOwner, release, release, {}).empty());
    auto next = Swing(body::MeleePhase::Release, 5); // A chain without a gap.
    next.variant = body::Strike::Heavy;
    const auto heavy = SwingSounds(kOwner, release, next, {});
    ASSERT_EQ(heavy.size(), 1u);
    EXPECT_EQ(heavy[0].event, "melee_swing_heavy");
    EXPECT_NE(heavy[0].event_id, light[0].event_id);
}

TEST(BodyActionSounds, ABlowSoundsOfWhatItMet) {
    using body::ContactLayer;
    using body::Defense;
    EXPECT_EQ(FirstEvent(ContactLayer::Hurt, Defense::Open), "melee_hit");
    EXPECT_EQ(FirstEvent(ContactLayer::Shield, Defense::Open), "melee_block");
    EXPECT_EQ(FirstEvent(ContactLayer::Guard, Defense::Block), "melee_block");
    EXPECT_EQ(FirstEvent(ContactLayer::Guard, Defense::Parry), "melee_parry");
    EXPECT_EQ(FirstEvent(ContactLayer::Guard, Defense::Perfect), "melee_parry_perfect");
    EXPECT_EQ(FirstEvent(ContactLayer::Guard, Defense::Broken), "melee_guard_break");

    const ImpactMaterials materials{.weapon = "steel", .target = "wood_dry"};
    const auto body_hit = ImpactSounds(Blow(ContactLayer::Hurt, Defense::Open), materials);
    EXPECT_EQ(body_hit.size(), 1u) << "a weapon does not ring on a body";
    auto blow = Blow(ContactLayer::World, Defense::Open);
    const auto wall = ImpactSounds(blow, materials);
    ASSERT_EQ(wall.size(), 2u);
    EXPECT_EQ(wall[0].material, "wood_dry");
    EXPECT_EQ(wall[1].material, "steel");
    EXPECT_FLOAT_EQ(Intensity(wall[0]), 0.5f);
    EXPECT_EQ(wall[0].state.position, glm::vec3(1.0f, 1.5f, 0.0f));
    // The same blow has the same identity, so a replay stays silent.
    EXPECT_EQ(ImpactSounds(blow, materials)[0].event_id, wall[0].event_id);
    blow.contact.glance = true;
    EXPECT_FLOAT_EQ(Intensity(ImpactSounds(blow, materials)[0]), 0.25f);
}

TEST(BodyActionSounds, ALoosePropIsHeardOnceWhenHitAndWhenThrown) {
    auto blow = Blow(body::ContactLayer::Hurt, body::Defense::Open);
    blow.id.target = {body::BodyKind::Other, 40, 1};
    const auto hit = ImpactSounds(blow, {.weapon = "steel", .target = "wood_dry"});
    ASSERT_EQ(hit.size(), 1u);
    EXPECT_EQ(hit[0].material, "wood_dry");

    using enum Luminumbra::world::PropHandling;
    const auto handled = [](Luminumbra::world::PropHandling what, std::uint64_t serial) {
        return PropHandsSound(
            {.what = what, .id = 40, .body = 7, .center = {1.0, 2.0, 3.0}, .speed_mps = 9.0f},
            serial);
    };
    EXPECT_EQ(handled(PickedUp, 1).event, "item_pick_up");
    EXPECT_EQ(handled(DragStarted, 1).event, "item_pick_up");
    EXPECT_EQ(handled(SetDown, 1).event, "item_put_down");
    EXPECT_EQ(handled(DragStopped, 1).event, "item_put_down");
    const auto thrown = handled(Thrown, 1);
    EXPECT_EQ(thrown.event, "item_throw");
    EXPECT_EQ(thrown.state.position, glm::vec3(1.0f, 2.0f, 3.0f));
    EXPECT_EQ(thrown.event_id, handled(Thrown, 1).event_id);
    EXPECT_NE(thrown.event_id, handled(Thrown, 2).event_id);
}

TEST(BodyActionSounds, EquippingAndTakingOffAreTwoSounds) {
    EquipChange change{.owner = 7, .tick = 20, .slot = 1, .on = true, .position = {}};
    const auto on = EquipSound(change);
    change.on = false;
    const auto off = EquipSound(change);
    EXPECT_EQ(on.event, "item_equip");
    EXPECT_EQ(off.event, "item_unequip");
    EXPECT_NE(on.event_id, off.event_id);
}

TEST(BodyActionSounds, RecoveryProvesAReleaseButACancelledWindupDoesNot) {
    const auto windup = Swing(body::MeleePhase::Windup, 8);
    auto recovery = Swing(body::MeleePhase::Recovery, 8);
    EXPECT_TRUE(SwingSounds(kOwner, windup, recovery, {}).empty());
    recovery.progress = 3;
    const auto missed = SwingSounds(kOwner, windup, recovery, {});
    ASSERT_EQ(missed.size(), 1u);
    const auto release = Swing(body::MeleePhase::Release, 8);
    const auto direct = SwingSounds(kOwner, windup, release, {});
    ASSERT_EQ(direct.size(), 1u);
    EXPECT_EQ(missed.front().event_id, direct.front().event_id);
    EXPECT_TRUE(SwingSounds(kOwner, release, recovery, {}).empty());
    EXPECT_TRUE(SwingSounds(kOwner, recovery, recovery, {}).empty());
}

TEST(BodyActionSounds, UnvoicedLevelsShareTheBodyAndUnknownActionsStaySilent) {
    for (unsigned level = 0; level < 3; ++level)
        EXPECT_STREQ(ActionCue(body::Strike::Riposte, level), "melee_swing_heavy");
    EXPECT_EQ(ActionCue(body::Strike::Light, 3), nullptr);
    EXPECT_EQ(ActionCue(static_cast<body::Defense>(255)), nullptr);
    EXPECT_EQ(ActionCue(AnimalDoing::Quiet), nullptr);
}
