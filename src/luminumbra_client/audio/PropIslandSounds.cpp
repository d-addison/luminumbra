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
                                               const PropSpeeds& after) {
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
        const std::string first = MaterialOf(scene, a, contact.first_solid);
        const std::string second = MaterialOf(scene, b, contact.second_solid);
        const auto pair = [&](std::uint64_t salt) {
            return Id(salt, contact.first, contact.second);
        };
        if (contact.onset && hit > kQuietestHitMps && heard.insert(pair(kPropHitSalt)).second) {
            const float force = hit / kFullHitMps * Weight(a, b);
            auto sound = Surface({first, 0.0f}, SurfaceContact::Impact, at, force);
            sound.event_id = Id(pair(kPropHitSalt), step.tick);
            out.push_back(sound);
            if (second != first) {
                sound = Surface({second, 0.0f}, SurfaceContact::Impact, at, force);
                sound.event_id = Id(pair(kPropHitSalt), step.tick, 1);
                out.push_back(sound);
            }
        }
        // Dragging is along a support that carries the prop.
        const float drag = std::hypot(is.x, is.z);
        if (!contact.onset && std::abs(contact.normal_y_milli) > 500 && drag > kQuietestDragMps &&
            m_drags.size() < kMaxDrags && heard.insert(pair(kPropDragSalt)).second)
            m_drags.push_back(Lasting(Surface({a ? first : second, 0.0f},
                                              SurfaceContact::Scrape,
                                              at,
                                              drag / kFullDragMps * Weight(a, b)),
                                      pair(kPropDragSalt)));
    }
    return out;
}

} // namespace Luminumbra::Client::Audio
