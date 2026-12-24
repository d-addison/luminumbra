#pragma once

#include "../rendering/TraceFieldRenderMirror.h"
#include "../rendering/TraceStamps.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/props/Vignette.h"

#include <cmath>
#include <cstdint>
#include <entt/entity/registry.hpp>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Luminumbra::Client {

// All history belongs to the client. Reading a const registry also avoids
// creating component pools in worlds without fire or predator participants.
struct TraceEvents {
    Rendering::TraceFieldRenderMirror mirror;
    Rendering::TraceStamps stamps;

    void bind_simulated(const world::SimulatedTraceField* field) {
        mirror.bind_simulated(field);
    }

    void seed(const nlohmann::json& ecotope) {
        if (mirror.simulated_source() != nullptr)
            return;
        const auto roads = ecotope.find("old_roads");
        if (roads == ecotope.end() || !roads->is_array())
            return;
        for (const auto& p : *roads) {
            if (p.is_array() && p.size() == 3 && p.at(0).is_number() && p.at(1).is_number() &&
                p.at(2).is_number())
                mirror.seed_road(
                    {p.at(0).get<float>(), p.at(1).get<float>(), p.at(2).get<float>()});
        }
    }

    void apply_storyline_stamps(std::span<const Props::StorylineTraceStamp> stamps,
                                std::uint64_t tick = 0) {
        for (const auto& entry : stamps) {
            const glm::vec3 at(static_cast<float>(entry.position[0]) * 0.001f,
                               static_cast<float>(entry.position[1]) * 0.001f,
                               static_cast<float>(entry.position[2]) * 0.001f);
            if (entry.stamp == "scorch" || entry.stamp == "burn" || entry.stamp == "ash" ||
                entry.stamp == "char") {
                mirror.burn(at, tick);
            } else if (entry.stamp == "stain" || entry.stamp == "blood" || entry.stamp == "spill" ||
                       entry.stamp == "oil") {
                mirror.stain(at);
            } else if (entry.stamp == "road" || entry.stamp == "rut" || entry.stamp == "wheel") {
                mirror.seed_road(at);
            } else {
                mirror.step(at);
            }
        }
    }

    template<typename Creature = void>
    void observe(const entt::registry& registry, std::uint64_t tick, std::optional<Vec3> feet) {
        if (mirror.simulated_source() != nullptr) {
            last_tick_ = tick;
            return;
        }
        if (last_tick_ == tick)
            return;
        last_tick_ = tick;
        if (feet && previous_) {
            const auto delta = *feet - *previous_;
            const float distance = glm::length(glm::vec2(delta.x, delta.z));
            if (distance < 4.f && (std::floor(feet->x) != std::floor(previous_->x) ||
                                   std::floor(feet->z) != std::floor(previous_->z)))
                mirror.step(*feet);
        }
        previous_ = feet;

        using namespace Components;
        std::unordered_map<entt::entity, BurnState> current;
        const auto fires = registry.view<const TransformComponent, const CombustibleComponent>();
        for (const auto entity : fires) {
            const auto& fuel = fires.get<const CombustibleComponent>(entity);
            const auto state = fuel.state();
            current.emplace(entity, state);
            const auto prior = fire_states_.find(entity);
            if (prior != fire_states_.end() && prior->second == state)
                continue;
            const auto at = fires.get<const TransformComponent>(entity).position;
            // Hold scorch through the scheduled burn. A completion event sets
            // the actual regrowth deadline, even if a short fire skipped a frame.
            if (state == BurnState::Burning)
                mirror.burn(at, tick + fuel.burn_ticks_remaining);
            else if (state == BurnState::Burnt && prior != fire_states_.end())
                mirror.burn(at, tick);
        }
        fire_states_ = std::move(current);

        if constexpr (!std::is_void_v<Creature>) {
            std::unordered_set<entt::entity> caught;
            const auto creatures = registry.view<const TransformComponent, const Creature>();
            for (const auto entity : creatures) {
                if (!creatures.template get<const Creature>(entity).eaten)
                    continue;
                caught.insert(entity);
                if (!caught_.contains(entity))
                    mirror.stain(creatures.template get<const TransformComponent>(entity).position);
            }
            caught_ = std::move(caught);
        }
    }

private:
    std::optional<std::uint64_t> last_tick_;
    std::optional<Vec3> previous_;
    std::unordered_map<entt::entity, Components::BurnState> fire_states_;
    std::unordered_set<entt::entity> caught_;
};

} // namespace Luminumbra::Client
