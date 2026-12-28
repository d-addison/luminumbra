#pragma once

#include "RenderHistory.h"

#include <array>
#include <optional>
#include <string_view>
#include <vector>

#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>

namespace Luminumbra::Rendering::Motion {

enum class Scene {
    Quads,
    RunCycle,
    Gait,
    Occluder,
    Foliage,
    Water,
    Particles,
    Glass,
    Reset
};

struct Fixture {
    std::string_view name;
    Scene scene;
    std::optional<HistoryReset> reset = std::nullopt;
};

inline constexpr std::array kFixtures{
    Fixture{"quads", Scene::Quads},
    Fixture{"run_cycle", Scene::RunCycle},
    Fixture{"gait", Scene::Gait},
    Fixture{"occluder", Scene::Occluder},
    Fixture{"foliage", Scene::Foliage},
    Fixture{"water", Scene::Water},
    Fixture{"particles", Scene::Particles},
    Fixture{"glass", Scene::Glass},
    Fixture{"first_visibility", Scene::Reset, HistoryReset::FirstVisibility},
    Fixture{"reuse", Scene::Reset, HistoryReset::Reuse},
    Fixture{"mesh_change", Scene::Reset, HistoryReset::MeshChange},
    Fixture{"skeleton_change", Scene::Reset, HistoryReset::SkeletonChange},
    Fixture{"teleport", Scene::Reset, HistoryReset::Teleport},
    Fixture{"camera_cut", Scene::Reset, HistoryReset::CameraCut},
    Fixture{"resize", Scene::Reset, HistoryReset::Resize},
    Fixture{"render_scale_change", Scene::Reset, HistoryReset::RenderScaleChange},
    Fixture{"window_mode_change", Scene::Reset, HistoryReset::WindowModeChange},
    Fixture{"device_reset", Scene::Reset, HistoryReset::DeviceReset}};

inline constexpr int kFrameCount = 7;
inline constexpr int kResetFrame = 3;

enum class Material {
    Solid,
    Stripes,
    Shadow,
    Glass,
    Particle
};

// Draw order and layer index are stable across consecutive frames. The two
// columns of a bone's rotation are axis and its perpendicular (-y, x).
struct Layer {
    glm::dvec2 origin;
    glm::ivec2 size;
    int depth;
    int luma;
    Material material = Material::Solid;
    glm::ivec2 axis{1, 0};
    int tip_offset = 0;
    int scroll = 0;
};

struct FrameScript {
    glm::ivec2 render_size{40, 24};
    glm::ivec2 output_size{40, 24};
    std::optional<HistoryReset> reset;
    std::vector<Layer> layers;
    // Current clip coordinates to previous clip coordinates, as in TAAU.
    glm::mat4 previous_clip{1.0f};
};

using Script = std::array<FrameScript, kFrameCount>;
Script MakeScript(Fixture fixture);

// The world-swap sequence: the same scene as a reset, with a differently lit world from the swap
// on.
inline constexpr Fixture kWorldChange{"world_change", Scene::Reset, HistoryReset::WorldSwap};
Script MakeWorldChangeScript();

// Linear grayscale and device depth in byte levels. Depth zero is clear.
// Motion is round-tripped through RG16F before use by any consumer.
struct Pixel {
    int luma = 16;
    int depth = 0;
    glm::vec2 motion{0};
    int reactive = 0;
    int composition = 0;
    bool disoccluded = true;
};

struct ReferenceFrame {
    glm::ivec2 size;
    std::optional<HistoryReset> reset;
    std::vector<Pixel> pixels;
    glm::mat4 previous_clip{1.0f};

    glm::ivec2 previous_pixel(glm::ivec2 p) const;
    bool depth_matches(glm::ivec2 p, int previous_depth) const;

    bool contains(glm::ivec2 p) const {
        return p.x >= 0 && p.x < size.x && p.y >= 0 && p.y < size.y;
    }

    std::size_t index(glm::ivec2 p) const {
        return static_cast<std::size_t>(p.y * size.x + p.x);
    }
};

using Reference = std::array<ReferenceFrame, kFrameCount>;
Reference Rasterize(const Script& script);

} // namespace Luminumbra::Rendering::Motion
