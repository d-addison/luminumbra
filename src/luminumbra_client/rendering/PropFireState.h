#pragma once

#include "GBufferInstanceData.h"
#include "kit/SurfaceStateModel.h"
#include "luminumbra_common/components/CombustionComponents.h"

#include <algorithm>
#include <entt/entity/registry.hpp>

namespace Luminumbra::Rendering {

// One-way read of the fire simulation. A destroyed or cooled prop keeps its
// char and stops glowing.
[[nodiscard]] inline PropSurfaceState
LivePropFire(const Components::CombustibleComponent& fuel,
             const Components::PropCombustionComponent& prop) {
    const auto look = SurfaceStateModel::Combustion(static_cast<float>(prop.heat_milli) / 1000.f,
                                                    static_cast<float>(prop.char_milli) / 1000.f,
                                                    fuel.state() == Components::BurnState::Burning,
                                                    prop.ember_ticks_remaining > 0);
    return {look.char_fraction, look.ember_glow, 0};
}

// Authored state is the floor, so a prop placed charred stays charred.
// Returns whether the entity carries live fire and must be read every frame.
inline bool ApplyPropFire(StaticInstanceSurface& surface,
                          const entt::registry& registry,
                          entt::entity entity,
                          const PropSurfaceState& authored = {}) {
    PropSurfaceState state = authored;
    const auto* fuel = registry.try_get<const Components::CombustibleComponent>(entity);
    const auto* prop = registry.try_get<const Components::PropCombustionComponent>(entity);
    const bool live = fuel && prop;
    if (live) {
        const auto fire = LivePropFire(*fuel, *prop);
        state.char_fraction = std::max(state.char_fraction, fire.char_fraction);
        state.ember_glow = std::max(state.ember_glow, fire.ember_glow);
    }
    PackPropFire(surface, state.char_fraction, state.ember_glow);
    return live;
}
} // namespace Luminumbra::Rendering
