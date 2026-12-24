#pragma once

#include "app/KitBrowser.h"
#include "world/GroundObjectStore.h"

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

    std::shared_ptr<const Rendering::StaticDrawSnapshot>
    Snapshot(const world::GroundObjectStore* ground) {
        if (!ground) {
            landings.clear();
            parts.clear();
            snapshot.reset();
            return {};
        }
        for (auto it = parts.begin(); it != parts.end();) {
            const auto* object = ground->find(it->first);
            if (!object) {
                it = parts.erase(it);
                snapshot.reset();
                continue;
            }
            const auto position = glm::dvec3(object->x_mm, object->y_mm, object->z_mm) / 1000.0;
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
                placement[12] = offset.x;
                placement[13] = offset.y;
                placement[14] = offset.z;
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
    };
    std::vector<KitLanding> landings;
    std::map<std::uint64_t, Part> parts;
    std::shared_ptr<const Rendering::StaticDrawSnapshot> snapshot;
    std::uint64_t revision = 0;
};

} // namespace Luminumbra::Client::App
