#pragma once

#include "app/KitBrowser.h"
#include "world/GroundObjectStore.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {

// A placed part that came to rest on the ground, for its impact sound.
struct KitLanding {
    std::uint64_t id = 0;
    std::string material; // Physical material ID; empty when the part names none.
    glm::dvec3 position{};
};

// A part in somebody's hand, at the middle of the grip.
struct HeldPart {
    std::uint64_t id = 0;
    glm::dvec3 position{};
    float yaw = 0.0f; // radians about +y
    friend bool operator==(const HeldPart&, const HeldPart&) = default;
};

// Session-local presentation only. The ground store owns settlement and lifetime.
class KitGroundDraws {
public:
    // Each landing once.
    [[nodiscard]] std::vector<KitLanding> TakeLandings() {
        return std::exchange(landings, {});
    }

    void Track(std::uint64_t id, const KitPlacement& request) {
        parts.insert_or_assign(
            id, Part{request.draws, request.position, request.position, request.material});
        snapshot.reset();
    }

    // The parts that are in a hand now, until the next call. They keep their looks while they are
    // off the ground.
    void SetHeld(std::vector<HeldPart> now) {
        std::erase_if(now, [&](const HeldPart& one) { return !parts.contains(one.id); });
        if (now == held)
            return;
        held = std::move(now);
        snapshot.reset();
    }

    // Empty for an object that no part stands for, or a part that names no material.
    [[nodiscard]] std::string Material(std::uint64_t id) const {
        const auto part = parts.find(id);
        return part == parts.end() ? std::string{} : part->second.material;
    }

    std::shared_ptr<const Rendering::StaticDrawSnapshot>
    Snapshot(const world::GroundObjectStore* ground) {
        if (!ground) {
            landings.clear();
            parts.clear();
            held.clear();
            snapshot.reset();
            return {};
        }
        for (auto it = parts.begin(); it != parts.end();) {
            const auto* object = ground->find(it->first);
            const auto hand = std::ranges::find(held, it->first, &HeldPart::id);
            if (!object && hand != held.end()) {
                it->second.position = hand->position;
                it->second.yaw = hand->yaw;
                it->second.carried = true;
                ++it;
                continue;
            }
            if (!object) {
                it = parts.erase(it);
                snapshot.reset();
                continue;
            }
            const auto position = glm::dvec3(object->x_mm, object->y_mm, object->z_mm) / 1000.0;
            if (std::exchange(it->second.carried, false)) {
                // Putting down has a sound of its own. Only a throw comes to rest elsewhere.
                it->second.falling = glm::distance(it->second.position, position) > 2.5;
                it->second.yaw = 0.0f;
                snapshot.reset();
            }
            if (it->second.position != position) {
                it->second.position = position;
                snapshot.reset();
            }
            if (object->settled() && std::exchange(it->second.falling, false))
                landings.push_back({it->first, it->second.material, position});
            ++it;
        }
        if (parts.empty())
            snapshot.reset();
        else if (!snapshot) {
            auto next = std::make_shared<Rendering::StaticDrawSnapshot>();
            next->revision = ++revision;
            for (const auto& [id, part] : parts) {
                const auto offset = part.position - part.pivot;
                auto placement = Rendering::kStaticIdentity;
                // Turned about the pivot, then moved from there.
                const double c = std::cos(part.yaw), s = std::sin(part.yaw);
                placement[0] = c;
                placement[2] = -s;
                placement[8] = s;
                placement[10] = c;
                placement[12] = part.position.x - c * part.pivot.x - s * part.pivot.z;
                placement[13] = offset.y;
                placement[14] = part.position.z + s * part.pivot.x - c * part.pivot.z;
                const auto moved = Rendering::PlaceStaticDraws(
                    *part.draws, "ground_" + std::to_string(id), placement, revision);
                // Settlement preserves per-instance variation and translates the story waterline.
                for (std::size_t i = 0; i < moved->draws.size(); ++i) {
                    const auto& original = part.draws->draws[i];
                    auto& draw = next->draws.emplace_back(moved->draws[i]);
                    draw.variation = original.variation;
                    draw.story = original.story;
                    draw.story_origin_y = original.story_origin_y + offset.y;
                }
            }
            snapshot = std::move(next);
        }
        return snapshot;
    }

private:
    struct Part {
        std::shared_ptr<const Rendering::StaticDrawSnapshot> draws;
        glm::dvec3 pivot, position;
        std::string material;
        bool falling = true; // A placed part starts off the ground.
        bool carried = false;
        float yaw = 0.0f;
    };
    std::vector<KitLanding> landings;
    std::vector<HeldPart> held;
    std::map<std::uint64_t, Part> parts;
    std::shared_ptr<const Rendering::StaticDrawSnapshot> snapshot;
    std::uint64_t revision = 0;
};

} // namespace Luminumbra::Client::App
