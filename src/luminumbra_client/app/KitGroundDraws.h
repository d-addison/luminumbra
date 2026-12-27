#pragma once

#include "app/JoinedDraws.h"
#include "app/KitBrowser.h"
#include "world/GroundObjectStore.h"

#include <algorithm>
#include <array>
#include <deque>
#include <glm/geometric.hpp>
#include <map>
#include <string>
#include <unordered_map>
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
    static constexpr std::size_t kMaxWaiting = 640;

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
    void SetHeld(const std::vector<HeldPart>& now) {
        held.clear();
        for (const auto& item : now)
            held.emplace(item.id, item.position);
    }

    // A failed retry rotates the queue. Keep the position index across frames and compare
    // only the lowest id at each visible position, the same one a grab would target.
    void SetWaiting(const std::deque<world::GroundObject>& drops,
                    const glm::dvec3& eye,
                    double range,
                    const auto& model) {
        const auto count = (std::min)(drops.size(), kMaxWaiting);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& item = drops.at(i);
            if (!item.id)
                continue;
            const auto offset = glm::dvec3(item.x_mm, item.y_mm, item.z_mm) / 1000.0 - eye;
            if (glm::dot(offset, offset) > range * range)
                continue;
            auto& next = waiting[{item.x_mm, item.y_mm, item.z_mm}].next;
            if (!next.id || item.id < next.id)
                next = {item.id, item.type};
        }
        bool changed = false;
        for (auto it = waiting.begin(); it != waiting.end();) {
            auto& slot = it->second;
            if (!slot.next.id) {
                it = waiting.erase(it);
                changed = true;
                continue;
            }
            changed |= slot.shown != slot.next;
            slot.shown = std::exchange(slot.next, {});
            ++it;
        }
        if (!changed)
            return;

        waitingMaterials.clear();
        waitingSnapshot.reset();
        if (waiting.empty())
            return;
        auto list = std::make_shared<Rendering::StaticDrawSnapshot>();
        list->revision = ++revision;
        for (const auto& [mm, slot] : waiting) {
            const auto& part = model(slot.shown.type);
            const auto at = glm::dvec3(mm[0], mm[1], mm[2]) / 1000.0;
            Append(*list, slot.shown.id, *part.draws, at - part.position);
            waitingMaterials.emplace(slot.shown.id, part.material);
        }
        waitingSnapshot = std::move(list);
    }

    // Null for an object that no part stands for.
    [[nodiscard]] const Part* Tracked(std::uint64_t id) const {
        const auto part = parts.find(id);
        return part == parts.end() ? nullptr : &part->second;
    }

    // Empty for an object that no part stands for, or a part that names no material.
    [[nodiscard]] std::string Material(std::uint64_t id) const {
        if (const auto* part = Tracked(id))
            return part->material;
        const auto drop = waitingMaterials.find(id);
        return drop == waitingMaterials.end() ? std::string{} : drop->second;
    }

    std::shared_ptr<const Rendering::StaticDrawSnapshot>
    Snapshot(const world::GroundObjectStore* ground) {
        if (!ground) {
            landings.clear();
            parts.clear();
            held.clear();
            waiting.clear();
            waitingMaterials.clear();
            waitingSnapshot.reset();
            combined = {};
            snapshot.reset();
            return {};
        }
        for (auto it = parts.begin(); it != parts.end();) {
            const auto* object = ground->find(it->first);
            const auto hand = held.find(it->first);
            if (!object && hand != held.end()) {
                it->second.position = hand->second;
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
                Append(*next, id, *part.draws, part.position - part.pivot);
            }
            snapshot = std::move(next);
        }
        return combined.Join(snapshot, waitingSnapshot);
    }

private:
    static void Append(Rendering::StaticDrawSnapshot& list,
                       std::uint64_t id,
                       const Rendering::StaticDrawSnapshot& source,
                       const glm::dvec3& offset) {
        auto placement = Rendering::kStaticIdentity;
        placement[12] = offset.x;
        placement[13] = offset.y;
        placement[14] = offset.z;
        const auto moved = Rendering::PlaceStaticDraws(
            source, "ground_" + std::to_string(id), placement, list.revision);
        // Preserve the appearance of each instance as it moves.
        for (std::size_t i = 0; i < moved->draws.size(); ++i) {
            const auto& original = source.draws[i];
            auto& draw = list.draws.emplace_back(moved->draws[i]);
            draw.variation = original.variation;
            draw.story = original.story;
            draw.story_origin_y = original.story_origin_y + offset.y;
        }
    }

    struct Drop {
        std::uint64_t id = 0;
        std::uint32_t type = 0;
        bool operator==(const Drop&) const = default;
    };
    struct Slot {
        Drop shown, next;
    };

    std::vector<KitLanding> landings;
    std::unordered_map<std::uint64_t, glm::dvec3> held;
    std::map<std::uint64_t, Part> parts;
    std::map<std::array<std::int64_t, 3>, Slot> waiting;
    std::map<std::uint64_t, std::string> waitingMaterials;
    std::shared_ptr<const Rendering::StaticDrawSnapshot> waitingSnapshot;
    JoinedDraws combined;
    std::shared_ptr<const Rendering::StaticDrawSnapshot> snapshot;
    std::uint64_t revision = 0;
};

} // namespace Luminumbra::Client::App
