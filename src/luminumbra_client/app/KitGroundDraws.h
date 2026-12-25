#pragma once

#include "app/KitBrowser.h"
#include "world/GroundObjectStore.h"

#include <algorithm>
#include <glm/geometric.hpp>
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

// A part in somebody's hand, at the middle of the grip, or on its way after a throw.
struct HeldPart {
    std::uint64_t id = 0;
    std::uint32_t type = 0; // The saved item type. It names the model after a load.
    glm::dvec3 position{};
    float yaw = 0.0f; // radians about +y
    friend bool operator==(const HeldPart&, const HeldPart&) = default;
};

// Session-local presentation only. The ground store owns settlement and lifetime.
class KitGroundDraws {
public:
    struct Part {
        std::shared_ptr<const Rendering::StaticDrawSnapshot> draws;
        glm::dvec3 pivot{}, position{};
        std::string material;
        bool falling = true; // A placed part starts off the ground.
        bool carried = false;
        bool found = false; // It lay there already; nobody placed it in this run.
    };

    // Each landing once.
    [[nodiscard]] std::vector<KitLanding> TakeLandings() {
        return std::exchange(landings, {});
    }

    void Track(std::uint64_t id, const KitPlacement& request) {
        parts.insert_or_assign(
            id, Part{request.draws, request.position, request.position, request.material});
        snapshot.reset();
    }

    // An item that lies in the world, as after a load or in somebody else's world. It made its
    // landing sound long ago.
    void TrackFound(std::uint64_t id, const KitPlacement& request) {
        Track(id, request);
        auto& part = parts.at(id);
        part.falling = false;
        part.found = true;
    }

    // Lets go of the found items that lie further than `range` metres from `eye`. They are found
    // again when the player comes back.
    void ForgetFar(const glm::dvec3& eye, double range) {
        if (std::erase_if(parts, [&](const auto& entry) {
                const auto& part = entry.second;
                return part.found && !part.carried && glm::distance(part.position, eye) > range;
            }) != 0)
            snapshot.reset();
    }

    [[nodiscard]] std::size_t size() const {
        return parts.size();
    }

    // The parts that are in a hand now, until the next call. They keep their looks while they are
    // off the ground, but HeldDraws draws them.
    void SetHeld(std::vector<HeldPart> now) {
        held = std::move(now);
    }

    // Null for an object that no part stands for.
    [[nodiscard]] const Part* Tracked(std::uint64_t id) const {
        const auto part = parts.find(id);
        return part == parts.end() ? nullptr : &part->second;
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
                if (!std::exchange(it->second.carried, true))
                    snapshot.reset();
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
                // Putting down and the end of a throw have sounds of their own.
                it->second.falling = false;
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
        const auto resting = [](const auto& entry) {
            return !entry.second.carried;
        };
        if (std::ranges::none_of(parts, resting))
            snapshot.reset();
        else if (!snapshot) {
            auto next = std::make_shared<Rendering::StaticDrawSnapshot>();
            next->revision = ++revision;
            for (const auto& [id, part] : parts) {
                if (part.carried)
                    continue;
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
    std::vector<KitLanding> landings;
    std::vector<HeldPart> held;
    std::map<std::uint64_t, Part> parts;
    std::shared_ptr<const Rendering::StaticDrawSnapshot> snapshot;
    std::uint64_t revision = 0;
};

} // namespace Luminumbra::Client::App
