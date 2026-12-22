#pragma once

#include <cstdint>
#include <string_view>

namespace Luminumbra::Rendering {

// Identifies the producer of correspondence for a surface. This is independent
// of whether RenderHistory has a valid previous motion plane this frame.
enum class HistoryClass : std::uint8_t {
    Rigid,
    Skinned,
    Foliage,
    Water,
    Particles,
    Transparent,
    Sky,
    Other
};

struct HistoryRoute {
    std::string_view name;
    std::string_view motion_path;
};

constexpr HistoryRoute HistoryRouteFor(HistoryClass history_class) {
    switch (history_class) {
        case HistoryClass::Rigid:
            return {"rigid", "previous_model_view_projection"};
        case HistoryClass::Skinned:
            return {"skinned", "previous_joint_palette"};
        case HistoryClass::Foliage:
            return {"foliage", "previous_wind_deformation"};
        case HistoryClass::Water:
            return {"water", "previous_water_surface_and_flow"};
        case HistoryClass::Particles:
            return {"particles", "previous_particle_position"};
        case HistoryClass::Transparent:
            return {"transparent", "underlying_motion_with_reactive_and_composition_masks"};
        case HistoryClass::Sky:
            return {"sky", "previous_view_rotation"};
        case HistoryClass::Other:
            return {"other", "preserve_scene_motion"};
    }
    return {};
}

} // namespace Luminumbra::Rendering
