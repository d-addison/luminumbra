#pragma once

// Draws the items of a visited world that lie near the viewer or fly through the air, as small
// plain boxes, until items have models of their own. It only reads the world.

#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/world/SessionAction.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <string>

#include <glm/vec3.hpp>

#include <entt/entity/registry.hpp>

namespace Luminumbra::Client::App {

class ItemStandIns {
public:
    static constexpr float kRange = 48.0f; // metres
    static constexpr std::size_t kMaxItems = 256;

    // Writes the box into `directory`, where it must stay while items are drawn. False and
    // `error` when that fails: then nothing is drawn.
    bool Prepare(const std::filesystem::path& directory, std::string& error);

    // Items that something else draws. They get no box.
    std::function<bool(const world::GroundObject&)> has_model;

    // Call it once per frame after the ticks. `tick` is the newest one. `scene` must not be
    // the simulated registry.
    void Update(entt::registry& scene,
                const world::GroundObjectStore& ground,
                std::span<const world::ThrownItem> thrown,
                std::uint64_t tick,
                const glm::vec3& eye,
                float seconds,
                float tick_seconds);
    // The scene is gone, or about to go.
    void Forget() {
        m_items.clear();
    }
    [[nodiscard]] std::size_t size() const {
        return m_items.size();
    }

private:
    struct Item {
        entt::entity entity = entt::null;
        glm::vec3 before{0.0f};
        glm::vec3 now{0.0f};
        bool seen = false;
    };
    void See(entt::registry& scene, const world::GroundObject& item, float lift, bool new_tick);

    std::string m_mesh;
    luminumbra::animation::Skeleton m_skeleton;
    std::map<std::uint64_t, Item> m_items;
    std::uint64_t m_tick = 0;
    float m_since_tick = 0.0f; // seconds
};

} // namespace Luminumbra::Client::App
