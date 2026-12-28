#include "audio/PropIslandSounds.h"

#include "audio/WorldSoundDetail.h"

#include <set>
#include <string>

namespace Luminumbra::Client::Audio {
namespace {
using namespace Detail;

constexpr std::uint64_t kPropHitSalt = 0x70;
constexpr std::uint64_t kPropDragSalt = 0x71;
constexpr float kQuietestHitMps = 0.15f; // A prop that only settles.
constexpr float kFullHitMps = 6.0f;
constexpr float kQuietestDragMps = 0.12f;
constexpr float kFullDragMps = 2.5f;
constexpr float kFullMassG = 20'000.0f; // Lighter props sound weaker.
constexpr float kLightestPart = 0.35f;
constexpr std::size_t kMaxDrags = 6;

const Systems::PropBody* BodyOf(const Systems::PropScene& scene, std::uint64_t id) {
    const auto found = std::ranges::find(scene.bodies, id, &Systems::PropBody::id);
    return found != scene.bodies.end() ? &*found : nullptr;
}

std::string
MaterialOf(const Systems::PropScene& scene, const Systems::PropBody* prop, std::uint32_t solid) {
    if (!prop)
        return solid > 0 && solid <= scene.obstacles.size() ? scene.obstacles[solid - 1].material_id
                                                            : scene.floor_material_id;
    return solid < prop->solids.size() ? prop->solids[solid].material_id : std::string{};
}

float Weight(const Systems::PropBody* a, const Systems::PropBody* b) {
    std::uint32_t mass = 0;
    if (a)
        mass = a->mass_g;
    if (b)
        mass = mass == 0 ? b->mass_g : std::min(mass, b->mass_g);
    return kLightestPart +
           (1.0f - kLightestPart) * std::sqrt(Unit(static_cast<float>(mass) / kFullMassG));
}

} // namespace

std::vector<WorldSound> PropIslandSounds::Step(const Systems::PropScene& scene,
                                               const Systems::PropStep& step,
                                               const glm::vec3& origin,
                                               const PropSpeeds& before,
                                               const PropSpeeds& after,
                                               const PropGround& ground,
                                               std::uint64_t island) {
    m_drags.clear();
    std::vector<WorldSound> out;
    std::set<std::uint64_t> heard; // One hit and one drag for each pair, however many points touch.
    const auto closing =
        [](const PropSpeeds& speeds, const Systems::PropBody* a, const Systems::PropBody* b) {
            const glm::vec3 none(0.0f);
            return (a ? speeds(a->id) : none) - (b ? speeds(b->id) : none);
        };
    for (const auto& contact : step.contacts) {
        const auto* a = BodyOf(scene, contact.first);
        const auto* b = BodyOf(scene, contact.second);
        if (!a && !b)
            continue;
        const glm::vec3 at = origin + Metres(contact.point_mm);
        const glm::vec3 was = closing(before, a, b);
        const glm::vec3 is = closing(after, a, b);
        // What the contact took away. A prop falling past another loses nothing.
        const float hit = glm::length(was - is);
        const auto pair = [&](std::uint64_t salt) {
            // Step ticks are local to an island. Distinguish a later throw of the same
            // object and two obstacles that both have the fixed body's zero ID.
            return Id(salt,
                      island,
                      contact.first,
                      contact.second,
                      a ? 0 : contact.first_solid,
                      b ? 0 : contact.second_solid);
        };
        // At a rolling contact the rim cancels the travel of the centre. Blend
        // continuously into a lower, softer version of the same material voice.
        const auto rim = [&](const Systems::PropBody* prop) {
            if (!prop)
                return glm::vec3(0.0f);
            const auto [x, y, z] = prop->position;
            const auto [sx, sy, sz] = prop->spin;
            return glm::cross(glm::vec3(sx, sy, sz), Metres(contact.point_mm) - glm::vec3(x, y, z));
        };
        const auto relative = is + rim(a) - rim(b);
        const float slip = std::hypot(relative.x, relative.z);
        const float drag = std::max(std::hypot(is.x, is.z), slip);
        const bool strikes =
            contact.onset && hit > kQuietestHitMps && heard.insert(pair(kPropHitSalt)).second;
        const bool slides = !contact.onset && std::abs(contact.normal_y_milli) > 500 &&
                            drag > kQuietestDragMps && m_drags.size() < kMaxDrags &&
                            heard.insert(pair(kPropDragSalt)).second;
        if (!strikes && !slides)
            continue;

        const auto floor = ground ? ground(at) : GroundSurface{};
        const auto material = [&](const Systems::PropBody* prop, std::uint32_t solid) {
            if (!prop && solid == 0 && !floor.material.empty())
                return std::string(floor.material);
            return MaterialOf(scene, prop, solid);
        };
        const auto first = material(a, contact.first_solid);
        const auto second = material(b, contact.second_solid);
        const float wet = Unit(floor.wetness);
        if (strikes) {
            const float force = hit / kFullHitMps * Weight(a, b);
            auto sound = Surface({first, wet}, SurfaceContact::Impact, at, force);
            sound.event_id = Id(pair(kPropHitSalt), step.tick);
            out.push_back(sound);
            if (second != first) {
                sound = Surface({second, wet}, SurfaceContact::Impact, at, force);
                sound.event_id = Id(pair(kPropHitSalt), step.tick, 1);
                out.push_back(sound);
            }
            if (floor.structure && ((!a && !contact.first_solid) || (!b && !contact.second_solid)))
                out.push_back(StructureSounds::Load(sound));
        } else {
            auto sound = Surface({a ? first : second, wet},
                                 SurfaceContact::Scrape,
                                 at,
                                 drag / kFullDragMps * Weight(a, b));
            const float rolling = 1.0f - slip / drag;
            sound.state.pitch *= 1.0f - 0.4f * rolling;
            sound.state.gain_db -= 6.0f * rolling;
            m_drags.push_back(Lasting(std::move(sound), pair(kPropDragSalt)));
        }
    }
    return out;
}

} // namespace Luminumbra::Client::Audio
