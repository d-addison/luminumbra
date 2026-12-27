#include "app/HandsPresentation.h"

#include "audio/WorldSoundDetail.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/LooseProps.h"
#include "rendering/Camera.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>

namespace Luminumbra::Client::App {
namespace body = luminumbra::body;
namespace {

constexpr float kPi = 3.14159265f;
// Where the own item floats before the eye, in metres. There is no hand to hold it yet.
constexpr float kAhead = 0.62f;
constexpr float kBeside = 0.30f;
constexpr float kBelow = 0.30f;
// A world that catches up runs through its past, which nobody needs to hear.
constexpr std::uint64_t kRecentTicks = 30;

// How far a strike has brought the hand across: -1 fully drawn back, +1 at its end, 0 at rest.
float Across(const body::MeleeState& melee) {
    const auto share = [](int part, int whole) {
        return whole > 0
                   ? std::clamp(static_cast<float>(part) / static_cast<float>(whole), 0.0f, 1.0f)
                   : 1.0f;
    };
    switch (melee.phase) {
        case body::MeleePhase::Windup:
            return -share(melee.elapsed, melee.windup);
        case body::MeleePhase::Release:
            return -1.0f + 2.0f * share(melee.elapsed, melee.release);
        case body::MeleePhase::Recovery:
            return 1.0f - share(melee.elapsed, melee.recovery);
        default:
            return 0.0f;
    }
}

glm::dvec3 Metres(const std::array<std::int64_t, 3>& mm) {
    return glm::dvec3(mm[0], mm[1], mm[2]) / 1000.0;
}

} // namespace

void HandsPresentation::Forget() {
    m_custody = {};
    m_arms.clear();
    m_heard.reset();
    m_tick = 0;
    m_since_tick = 0.0f;
}

std::vector<Audio::WorldSound>
HandsPresentation::Update(world::GameSession& session,
                          const body::BodyProfile& profile,
                          const KitGroundDraws& parts,
                          float seconds,
                          std::span<const Audio::StructureSurface> structures) {
    std::vector<Audio::WorldSound> sounds;
    m_since_tick += std::max(0.0f, seconds);
    HearLandings(session, parts, sounds);
    for (auto& arm : m_arms)
        arm.seen = false;
    for (const auto& entry : session.BodyRoster().entries()) {
        const auto& state = entry.ledger.state();
        if (state.key.kind != body::BodyKind::Avatar)
            continue;
        body::MeleeState melee;
        if (!body::ReadMelee(profile, state, melee))
            continue;
        auto arm = std::ranges::find(m_arms, state.key, &Arm::key);
        if (arm == m_arms.end()) {
            m_arms.push_back({state.key, melee, true});
            continue;
        }
        // Chest height, where the swing passes.
        const auto at = glm::vec3(Metres(state.position_mm)) + glm::vec3(0.0f, 1.2f, 0.0f);
        auto swing = Audio::SwingSounds(state.key, arm->melee, melee, at);
        sounds.insert(sounds.end(), swing.begin(), swing.end());
        arm->melee = melee;
        arm->seen = true;
    }
    std::erase_if(m_arms, [](const Arm& arm) { return !arm.seen; });

    Hear(session, parts, structures, sounds);
    return sounds;
}

std::vector<HeldPart> HandsPresentation::Held(const world::GameSession& session,
                                              const std::optional<body::BodyKey>& own,
                                              const Rendering::Camera& camera,
                                              const std::optional<glm::dvec3>& own_hand) const {
    std::vector<HeldPart> held;
    for (const auto& item : session.BodyCustody()) {
        const auto& object = item.object;
        const auto* entry = session.BodyRoster().Find(object.parent);
        if (!entry)
            continue;
        HeldPart part;
        part.id = object.key.id;
        part.type = object.type;
        const auto arm = std::ranges::find(m_arms, object.parent, &Arm::key);
        const float across = arm == m_arms.end() ? 0.0f : Across(arm->melee);
        const bool guard = arm != m_arms.end() && arm->melee.guard != 0;
        if (own && object.parent == *own) {
            const float side = guard ? 0.0f : kBeside * (1.0f - std::max(0.0f, across) * 2.0f);
            const float up = guard ? -0.12f : -kBelow + 0.2f * std::abs(across);
            part.position = own_hand ? *own_hand
                                     : glm::dvec3(camera.Position + camera.Front * kAhead +
                                                  camera.Right * side + camera.Up * up);
            part.yaw = glm::radians(90.0f - camera.Yaw) - across * 0.35f * kPi;
        } else {
            part.position = Metres(object.pose.position_mm);
            part.yaw =
                glm::radians(static_cast<float>(object.pose.yaw) / 256.0f) - across * 0.35f * kPi;
        }
        held.push_back(part);
    }
    const auto* const thrown = session.Thrown();
    if (!thrown)
        return held;
    // One tick behind, so that it moves evenly between two ticks.
    const float tick = static_cast<float>(session.GetSimulationClock().fixed_dt());
    const float behind = std::max(0.0f, tick - m_since_tick);
    for (const auto& flying : thrown->items()) {
        const auto& speed = flying.velocity_mm_s;
        const auto& item = flying.item;
        HeldPart part;
        part.id = item.id;
        part.type = item.type;
        part.position = Metres({item.x_mm, item.y_mm, item.z_mm}) -
                        Metres({speed[0], speed[1], speed[2]}) * static_cast<double>(behind);
        held.push_back(part);
    }
    return held;
}

void HandsPresentation::HearLandings(const world::GameSession& session,
                                     const KitGroundDraws& parts,
                                     std::vector<Audio::WorldSound>& out) {
    const auto now = session.GetSimulationTickCount();
    if (now == m_tick)
        return;
    const auto last = std::exchange(m_tick, now);
    m_since_tick = 0.0f;
    const auto* const thrown = session.Thrown();
    // Nothing that came down before the world was first shown is news.
    if (!thrown || !m_heard || now < last)
        return;
    for (const auto& deed : thrown->landed()) {
        if (deed.tick <= last || deed.tick + kRecentTicks < now)
            continue;
        Audio::WorldSound sound;
        sound.state.position = glm::vec3(Metres({deed.at_mm[0], deed.at_mm[1], deed.at_mm[2]}));
        sound.event_id = Audio::Detail::Id(0x6c, deed.item, deed.tick);
        sound.material = parts.Material(deed.item);
        if (sound.material.empty() && session.Items())
            if (const auto* item = session.Items()->FindByType(deed.item_type))
                sound.material = item->sound;
        if (!sound.material.empty())
            sound.contact = Audio::SurfaceContact::Impact;
        else
            sound.event = Audio::ActionCue(world::PropHandling::SetDown);
        out.push_back(std::move(sound));
    }
}

void HandsPresentation::Hear(world::GameSession& session,
                             const KitGroundDraws& parts,
                             std::span<const Audio::StructureSurface> structures,
                             std::vector<Audio::WorldSound>& out) {
    const auto& log = session.CombatLog();
    const std::uint64_t newest = log.empty() ? 0 : log.back().serial;
    if (!m_heard || newest < *m_heard) {
        m_heard = newest;
        return;
    }
    const auto material = [&](const body::BodyKey& object) {
        auto id = parts.Material(object.id);
        if (!id.empty() || !session.Items())
            return id;
        const auto sound = [&](std::uint32_t type) {
            const auto* item = session.Items()->FindByType(type);
            return item ? item->sound : std::string{};
        };
        for (const auto& held : session.BodyCustody())
            if (held.object.key == object)
                return sound(held.object.type);
        const auto* ground = session.GetGroundObjects().find(object.id);
        return ground ? sound(ground->type) : std::string{};
    };
    const auto add = [&](std::vector<Audio::WorldSound> sounds) {
        out.insert(out.end(), sounds.begin(), sounds.end());
    };
    for (const auto& [serial, tick, report] : log) {
        if (serial <= *m_heard || tick + kRecentTicks < session.GetSimulationTickCount())
            continue;
        body::CarryGraph hands;
        for (const auto& take : report.taken) {
            const auto carried = std::ranges::find_if(
                report.carried, [&](const auto& carry) { return carry.object.id == take.object; });
            if (carried == report.carried.end())
                continue;
            if (take.received) {
                out.push_back(
                    Audio::EquipSound({.owner = take.owner.id,
                                       .tick = tick,
                                       .position = glm::vec3(Metres(carried->pose.position_mm))}));
                continue;
            }
            body::CarryObject object;
            object.key = carried->object;
            object.pose = carried->pose;
            hands.objects.push_back(object);
        }
        // The sounds tell a pick-up from an object that was in the hand already.
        if (!hands.objects.empty())
            add(m_custody.Step(tick, {}, hands, material));
        for (auto& object : hands.objects)
            for (const auto& take : report.taken)
                if (take.object == object.key.id)
                    object.parent = take.owner;
        add(m_custody.Step(tick, report.custody, hands, material));

        for (const auto& impact : report.impacts) {
            Audio::ImpactMaterials materials;
            for (const auto& carry : report.carried)
                if (carry.owner == impact.id.action.key)
                    materials.weapon = material(carry.object);
            const auto& hit = impact.contact.hit;
            if (const auto* world = session.GetWorldSystem();
                world && impact.contact.layer == body::ContactLayer::World &&
                hit.target.kind == body::CandidateKind::Triangle) {
                const auto at =
                    glm::vec3(Metres({hit.point_mm[0], hit.point_mm[1], hit.point_mm[2]}));
                if (const auto* face = Audio::StructureAt(structures, at, false))
                    materials.target = face->material;
                else
                    materials.target = Audio::GroundMaterialId(world->SurfaceVertexMaterial(
                        at.x, at.z, world->GetTerrainHeightAt(at.x, at.z)));
            }
            const auto* const props = session.Props();
            if (props && impact.id.target.kind == body::BodyKind::Other)
                if (const auto prop = props->Find(impact.id.target.id))
                    if (const auto* const kind = props->Kinds()->Find(prop->kind))
                        materials.target = kind->material_id;
            add(Audio::ImpactSounds(impact, materials));
        }
    }
    m_heard = newest;
}

} // namespace Luminumbra::Client::App
