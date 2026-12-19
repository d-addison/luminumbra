#pragma once

#include <array>
#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

// Row order is shared by the albedo, OpenGL tangent normal and roughness arrays.
inline constexpr int kTerrainTextureResolution = 1024;
struct TerrainLayerAssets {
    const char* albedo;
    const char* normal;
    const char* roughness;
};
inline constexpr auto kTerrainLayers = std::to_array<TerrainLayerAssets>({
    {"data/textures/terrain/rock/rock_albedo_1024.ltex",
     "data/textures/terrain/rock/rock_normal_1024.ltex",
     "data/textures/terrain/rock/rock_roughness_1024.ltex"},
    {"data/textures/terrain/soil/soil_albedo_1024.ltex",
     "data/textures/terrain/soil/soil_normal_1024.ltex",
     "data/textures/terrain/soil/soil_roughness_1024.ltex"},
    {"data/textures/terrain/grass/grass_albedo_1024.ltex",
     "data/textures/terrain/grass/grass_normal_1024.ltex",
     "data/textures/terrain/grass/grass_roughness_1024.ltex"},
    {"data/textures/terrain/sand/sand_albedo_1024.ltex",
     "data/textures/terrain/sand/sand_normal_1024.ltex",
     "data/textures/terrain/sand/sand_roughness_1024.ltex"},
    {"data/textures/terrain/deepslate/deepslate_albedo_1024.ltex",
     "data/textures/terrain/deepslate/deepslate_normal_1024.ltex",
     "data/textures/terrain/deepslate/deepslate_roughness_1024.ltex"},
});

// Row 1 of the RGBA8 material LUT. The G-buffer recovers repeat metres from B.
inline glm::vec4 TerrainTextureRow(int albedo, int normal, float repeat_metres) {
    return {albedo >= 0 ? static_cast<float>(albedo) / 255.0f : 0.0f,
            normal >= 0 ? static_cast<float>(normal) / 255.0f : 0.0f,
            glm::clamp(repeat_metres / 64.0f, 0.0f, 1.0f),
            albedo >= 0 ? 1.0f : 0.0f};
}

} // namespace Luminumbra::Rendering
