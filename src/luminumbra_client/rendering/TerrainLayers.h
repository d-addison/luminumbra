#pragma once

#include <array>
#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

// Packed by tools/assets/ground_textures.py --pack. Row order is shared by the albedo, OpenGL
// tangent normal and roughness arrays.
inline constexpr int kTerrainTextureResolution = 1024;
struct TerrainLayerAssets {
    const char* albedo;
    const char* normal;
    const char* roughness;
};
inline constexpr auto kTerrainLayers = std::to_array<TerrainLayerAssets>({
    {"data/textures/ground/rock/rock_albedo_1024.ltex",
     "data/textures/ground/rock/rock_normal_1024.ltex",
     "data/textures/ground/rock/rock_roughness_1024.ltex"},
    {"data/textures/ground/soil/soil_albedo_1024.ltex",
     "data/textures/ground/soil/soil_normal_1024.ltex",
     "data/textures/ground/soil/soil_roughness_1024.ltex"},
    {"data/textures/ground/grass/grass_albedo_1024.ltex",
     "data/textures/ground/grass/grass_normal_1024.ltex",
     "data/textures/ground/grass/grass_roughness_1024.ltex"},
    {"data/textures/ground/sand/sand_albedo_1024.ltex",
     "data/textures/ground/sand/sand_normal_1024.ltex",
     "data/textures/ground/sand/sand_roughness_1024.ltex"},
    {"data/textures/ground/deepslate/deepslate_albedo_1024.ltex",
     "data/textures/ground/deepslate/deepslate_normal_1024.ltex",
     "data/textures/ground/deepslate/deepslate_roughness_1024.ltex"},
});

// Row 1 of the RGBA8 material LUT. The G-buffer recovers repeat metres from B.
inline glm::vec4 TerrainTextureRow(int albedo, int normal, float repeat_metres) {
    return {albedo >= 0 ? static_cast<float>(albedo) / 255.0f : 0.0f,
            normal >= 0 ? static_cast<float>(normal) / 255.0f : 0.0f,
            glm::clamp(repeat_metres / 64.0f, 0.0f, 1.0f),
            albedo >= 0 ? 1.0f : 0.0f};
}

} // namespace Luminumbra::Rendering
