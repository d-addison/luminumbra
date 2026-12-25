#include "audio/BodyActionSounds.h"

#include "audio/WorldSoundDetail.h"
#include "luminumbra_common/body/HeldMotion.h"
#include "luminumbra_common/body/RoleContacts.h"
#include "luminumbra_common/world/LooseProps.h"

#include <utility>

namespace Luminumbra::Client::Audio {
namespace {
namespace body = luminumbra::body;
using namespace Detail;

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
            out.push_back(
                Once(Named("item_throw", At(event.destination), speed / kFullThrowMps), id));
        } else {
            out.push_back(Once(Named("item_put_down", At(event.destination), 0.5f), id));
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
                out.push_back(
                    Once(Named("item_pick_up", At(object.pose), 0.5f), Id(kPickUpSalt, key, tick)));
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
    if (now.phase != body::MeleePhase::Release ||
        (before.phase == body::MeleePhase::Release && before.action == now.action))
        return {};
    const bool heavy = now.variant != body::Strike::Light;
    return {Once(Named(heavy ? "melee_swing_heavy" : "melee_swing_light", at, heavy ? 1.0f : 0.6f),
                 Id(kSwingSalt, BodyKeyId(kSwingSalt, who), now.action, now.start))};
}

WorldSound PropHandsSound(const world::PropHandsReport& report, std::uint64_t serial) {
    using enum world::PropHandling;
    const auto id = Id(kPropHandsSalt, report.id, serial);
    const glm::vec3 at(report.center);
    switch (report.what) {
        case PickedUp:
        case DragStarted:
            return Once(Named("item_pick_up", at, 0.5f), id);
        case Thrown:
            return Once(
                Named("item_throw", at, std::clamp(report.speed_mps / kFullThrowMps, 0.1f, 1.0f)),
                id);
        case SetDown:
        case DragStopped:
            break;
    }
    return Once(Named("item_put_down", at, 0.5f), id);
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
    std::string_view event;
    switch (impact.defense) {
        case body::Defense::Open:
            // A shield in the way without a raised guard still takes the blow.
            event = impact.contact.layer == body::ContactLayer::Hurt ? "melee_hit" : "melee_block";
            break;
        case body::Defense::Parry:
            event = "melee_parry";
            break;
        case body::Defense::Perfect:
            event = "melee_parry_perfect";
            break;
        case body::Defense::Block:
            event = "melee_block";
            break;
        case body::Defense::Broken:
            event = "melee_guard_break";
            break;
    }
    std::vector<WorldSound> out{Once(Named(event, at, force), id(kHitSalt))};
    // Weapon on shield or weapon rings; a body does not.
    if (event != "melee_hit" && !materials.weapon.empty())
        out.push_back(Once(Surface({materials.weapon, 0.0f}, SurfaceContact::Impact, at, force),
                           id(kHitWeaponSalt)));
    return out;
}

WorldSound EquipSound(const EquipChange& change) {
    return Once(Named(change.on ? "item_equip" : "item_unequip", change.position, 0.5f),
                Id(kEquipSalt, change.owner, change.tick, change.slot, change.on));
}

} // namespace Luminumbra::Client::Audio
