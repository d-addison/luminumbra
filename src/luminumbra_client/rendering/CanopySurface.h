#pragma once

#include "Canopy.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <glm/glm.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

// The surface a kit tree brings for one mesh role, in place of the engine's own.
struct CanopyPage {
    static constexpr std::uint32_t kMaxSide = 2048;

    std::string material; // Name in the GLB, such as leaves_0.
    std::size_t role = 0; // Index in Canopy::roles.
    std::uint32_t side = 0;
    // KTX2 bytes of base colour with cutout alpha, tangent normal, and occlusion, roughness
    // and metallic. The renderer transcodes them to what the GPU supports.
    std::array<std::vector<std::uint8_t>, 3> maps;
    bool alphaTest = false;
    bool doubleSided = false;
    // Share of the light that crosses the surface where COLOR_0 alpha is 1, and its colour.
    float transmittedLight = 0;
    glm::vec3 transmittedTint{1};
};

// Reads a surface.json (canopy_kit_surface.v1) and its images. All variants share the pages.
// Throws, naming the page, when a value, an image or a role does not fit the trees.
std::vector<CanopyPage> LoadCanopySurface(std::string_view document,
                                          std::string_view expectedSha256,
                                          std::span<const Canopy> trees,
                                          const std::filesystem::path& directory);

} // namespace Luminumbra::Rendering
