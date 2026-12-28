#include "audio/BodyActionSounds.h"

#include "audio/WorldSoundDetail.h"
#include "luminumbra_common/body/HeldMotion.h"
#include "luminumbra_common/body/RoleContacts.h"
#include "luminumbra_common/world/LooseProps.h"
#include "luminumbra_common/world/SessionAction.h"

#include <utility>

namespace Luminumbra::Client::Audio {
namespace {
namespace body = luminumbra::body;
using namespace Detail;

using body::Defense;
using body::Strike;
using world::PropHandling;
using world::SessionActionKind;

// Each optional level names a complete event, sharing the base recording layers and
// adding the mechanism's voice. Empty slots keep the common event.
struct Binding {
    ActionSource source;
    const char* event;
    const char* reason = nullptr;
    std::array<const char*, 3> levels{};
};

constexpr Binding kActions[]{
    {SessionActionKind::Dig, nullptr, "The struck material supplies the impact"},
    {SessionActionKind::Fill, VerbEvent::kPlaceTerrain},
    {SessionActionKind::Plant, VerbEvent::kPlant},
    {SessionActionKind::Water, VerbEvent::kWater},
    {SessionActionKind::Fertilize, VerbEvent::kFertilize},
    {SessionActionKind::Harvest, VerbEvent::kHarvest},
    {SessionActionKind::PickUp, "item_pick_up"},
    {SessionActionKind::Throw, "item_throw"},
    {SessionActionKind::Equip, "item_equip"},
    {SessionActionKind::Strike, nullptr, "Only the body can release a strike"},
    {SessionActionKind::TendFire, nullptr, "Hearth state supplies fire transitions"},
    {SessionActionKind::Eat, "creature_feed"},
    {SessionActionKind::OpenContainer, nullptr, "The lid material owns the contact"},
    {SessionActionKind::CloseContainer, nullptr, "The lid material owns the contact"},
    {SessionActionKind::TakeOut, nullptr, "The receiving hand reports custody"},
    {SessionActionKind::PutIn, nullptr, "The container reports the item material"},
    {SessionActionKind::TakeToPack, nullptr, "The container reports the item material"},
    {SessionActionKind::PutFromPack, nullptr, "The container reports the item material"},
    {SessionActionKind::TakeAll, nullptr, "The container reports each transfer"},
    {SessionActionKind::StowInPack, "item_unequip"},
    {SessionActionKind::HoldFromPack, nullptr, "The receiving hand reports equipment"},
    {SessionActionKind::ArrangePack, "item_put_down"},
    {SessionActionKind::EatFromPack, "creature_feed"},
    {SessionActionKind::ChooseDeathCost, nullptr, "A settings choice makes no world sound"},
    {SessionActionKind::Watch, nullptr, "A region watch is a server view, not a body action"},
    {SessionActionKind::MakeItem, nullptr, "Pack making has no world sound cue yet"},
    {SessionActionKind::RepairItem, nullptr, "Pack repair has no world sound cue yet"},
    {SessionActionKind::InstallCell, nullptr, "Cell socket work has no world sound cue yet"},
    {SessionActionKind::EjectCell, nullptr, "Cell socket work has no world sound cue yet"},
    {SessionActionKind::SwapCell, nullptr, "Cell socket work has no world sound cue yet"},
    {SessionActionKind::SwapToolCells, nullptr, "Cell socket work has no world sound cue yet"},
    {SessionActionKind::RepairCell, nullptr, "Cell repair has no world sound cue yet"},
    {SessionActionKind::CrankCell, nullptr, "Cell cranking has no world sound cue yet"},
    {PropHandling::PickedUp, "item_pick_up"},
    {PropHandling::SetDown, "item_put_down"},
    {PropHandling::Thrown, "item_throw"},
    {PropHandling::DragStarted, "item_pick_up"},
    {PropHandling::DragStopped, "item_put_down"},
    {Strike::Light, "melee_swing_light"},
    {Strike::Heavy, "melee_swing_heavy"},
    {Strike::Riposte, "melee_swing_heavy"},
    {Strike::Master, "melee_swing_heavy"},
    {Defense::Open, "melee_hit"},
    {Defense::Parry, "melee_parry"},
    {Defense::Perfect, "melee_parry_perfect"},
    {Defense::Block, "melee_block"},
    {Defense::Broken, "melee_guard_break"},
    {AnimalMovement::DrawnFeet, nullptr, "Drawn feet report their contacts"},
    {AnimalMovement::Derived, nullptr, "The surface supplies each foot contact"},
    {AnimalMovement::Wings, "creature_wingbeat"},
    {AnimalDoing::Quiet, nullptr, "No vocal action"},
    {AnimalDoing::Eating, "creature_feed"},
    {AnimalDoing::Drinking, "creature_drink"},
    {AnimalDoing::Sleeping, "creature_sleep"},
    {AnimalDoing::Fleeing, nullptr, "Use the species call"},
    {AnimalDoing::Hunting, nullptr, "Use the species call"},
};

constexpr std::uint64_t kPickUpSalt = 0x50;
constexpr std::uint64_t kReleaseSalt = 0x52;
constexpr std::uint64_t kLandingSalt = 0x4f;
constexpr std::uint64_t kSwingSalt = 0x57;
constexpr std::uint64_t kHitSalt = 0x48;
constexpr std::uint64_t kHitWeaponSalt = 0x49;
constexpr std::uint64_t kEquipSalt = 0x45;
constexpr std::uint64_t kPropHandsSalt = 0x42;

// A hard throw and a hard swing; faster contacts are full strength.
constexpr float kFullThrowMps = 15.0f;
constexpr float kFullClosingMmS = 12'000.0f;
constexpr float kPutDownStrength = 0.2f; // Of the object on the ground, set down by hand.

glm::vec3 At(const body::SweepPose& pose) {
    return Metres(pose.position_mm);
}

WorldSound Once(WorldSound sound, std::uint64_t id) {
    sound.event_id = id;
    return sound;
}

} // namespace

const char* ActionCue(ActionSource source, unsigned technology) {
    const auto row = std::ranges::find(kActions, source, &Binding::source);
    if (row == std::end(kActions) || technology >= row->levels.size())
        return nullptr;
    return row->levels[technology] ? row->levels[technology] : row->event;
}

std::vector<WorldSound> CustodySounds::Step(std::uint64_t tick,
                                            const body::CustodyReport& report,
                                            const body::CarryGraph& graph,
                                            const ObjectMaterial& material) {
    std::vector<WorldSound> out;
    const auto strike = [&](const body::BodyKey& object, const glm::vec3& at, float intensity) {
        const std::string id = material ? material(object) : std::string{};
        // An object of unknown material is still a gap to report.
        out.push_back(Once(Surface({id, 0.0f}, SurfaceContact::Impact, at, intensity),
                           Id(kLandingSalt, BodyKeyId(kLandingSalt, object), tick)));
    };
    for (const auto& event : report.transfers) {
        const auto id =
            Id(kReleaseSalt, BodyKeyId(kReleaseSalt, event.object), event.tick, event.sequence);
        if (event.thrown) {
            const float speed = glm::length(Metres(event.velocity_mm_s));
            const auto cue = ActionCue(PropHandling::Thrown);
            out.push_back(Once(Named(cue, At(event.destination), speed / kFullThrowMps), id));
        } else {
            const auto cue = ActionCue(PropHandling::SetDown);
            out.push_back(Once(Named(cue, At(event.destination), 0.5f), id));
            strike(event.object, At(event.destination), kPutDownStrength);
        }
    }
    std::map<std::uint64_t, Seen> seen;
    for (const auto& object : graph.objects) {
        const auto key = BodyKeyId(kPickUpSalt, object.key);
        const Seen now{.held = object.parent.valid(),
                       .flying = object.in_flight,
                       .speed_mps = glm::length(Metres(object.velocity_mm_s))};
        if (const auto before = m_seen.find(key); before != m_seen.end()) {
            if (now.held && !before->second.held)
                out.push_back(Once(Named(ActionCue(PropHandling::PickedUp), At(object.pose), 0.5f),
                                   Id(kPickUpSalt, key, tick)));
            else if (before->second.flying && !now.flying && !now.held)
                strike(object.key,
                       At(object.pose),
                       std::max(0.1f, before->second.speed_mps / kFullThrowMps));
        }
        seen.emplace(key, now);
    }
    m_seen = std::move(seen);
    return out;
}

std::vector<WorldSound> SwingSounds(const body::BodyKey& who,
                                    const body::MeleeState& before,
                                    const body::MeleeState& now,
                                    const glm::vec3& at) {
    // A short release can lie entirely between two frames. A cancelled windup
    // also reaches recovery, but has made no release progress.
    const auto released = [](const body::MeleeState& state) {
        return state.phase == body::MeleePhase::Release ||
               (state.phase == body::MeleePhase::Recovery && state.progress != 0);
    };
    const char* cue = ActionCue(now.variant);
    if (!cue || !released(now) ||
        (released(before) && before.action == now.action && before.start == now.start))
        return {};
    const bool heavy = now.variant != body::Strike::Light;
    return {Once(Named(cue, at, heavy ? 1.0f : 0.6f),
                 Id(kSwingSalt, BodyKeyId(kSwingSalt, who), now.action, now.start))};
}

WorldSound PropHandsSound(const world::PropHandsReport& report, std::uint64_t serial) {
    const char* cue = ActionCue(report.what);
    if (!cue)
        return {};
    const float strength = report.what == PropHandling::Thrown
                               ? std::clamp(report.speed_mps / kFullThrowMps, 0.1f, 1.0f)
                               : 0.5f;
    return Once(Named(cue, glm::vec3(report.center), strength),
                Id(kPropHandsSalt, report.id, serial));
}

std::vector<WorldSound> ImpactSounds(const body::BodyImpact& impact,
                                     const ImpactMaterials& materials) {
    const auto& action = impact.id.action;
    const auto id = [&](std::uint64_t salt) {
        return Id(salt,
                  BodyKeyId(salt, action.key),
                  action.session_epoch,
                  action.control_epoch,
                  action.sequence,
                  BodyKeyId(salt, impact.id.target),
                  impact.id.ordinal,
                  impact.tick);
    };
    const glm::vec3 at = Metres(impact.contact.hit.point_mm);
    float force = std::max(0.1f, static_cast<float>(impact.contact.closing_mm_s) / kFullClosingMmS);
    if (impact.contact.glance)
        force *= 0.5f;

    if (impact.contact.layer == body::ContactLayer::World ||
        impact.id.target.kind == body::BodyKind::Other) {
        std::vector<WorldSound> out{Once(
            Surface({materials.target, 0.0f}, SurfaceContact::Impact, at, force), id(kHitSalt))};
        // A loose prop answers with its own material alone.
        if (!materials.weapon.empty() && impact.id.target.kind != body::BodyKind::Other)
            out.push_back(Once(Surface({materials.weapon, 0.0f}, SurfaceContact::Impact, at, force),
                               id(kHitWeaponSalt)));
        return out;
    }
    // Even without a raised guard, a shield in the way takes the blow.
    const auto defense =
        impact.defense == Defense::Open && impact.contact.layer != body::ContactLayer::Hurt
            ? Defense::Block
            : impact.defense;
    const char* event = ActionCue(defense);
    if (!event)
        return {};
    std::vector<WorldSound> out{Once(Named(event, at, force), id(kHitSalt))};
    // Weapon on shield or weapon rings; a body does not.
    if (defense != Defense::Open && !materials.weapon.empty())
        out.push_back(Once(Surface({materials.weapon, 0.0f}, SurfaceContact::Impact, at, force),
                           id(kHitWeaponSalt)));
    return out;
}

WorldSound EquipSound(const EquipChange& change) {
    const auto act = change.on ? SessionActionKind::Equip : SessionActionKind::StowInPack;
    return Once(Named(ActionCue(act), change.position, 0.5f),
                Id(kEquipSalt, change.owner, change.tick, change.slot, change.on));
}

} // namespace Luminumbra::Client::Audio
