#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <glm/glm.hpp>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

// The surface a kit brings for one ground cover part, in place of the engine's drawn blades.
struct CoverPage {
    static constexpr std::uint32_t kMinSide = 4;
    static constexpr std::uint32_t kMaxSide = 1024;
    static constexpr std::size_t kMaxPages = 16;

    std::string part; // The scatter part the page belongs to.
    // KTX2 bytes of base colour with cut-out alpha, tangent normal, and occlusion, roughness and
    // metallic with the leaf thickness in alpha. The renderer transcodes them to what the GPU
    // takes.
    std::array<std::vector<std::uint8_t>, 3> maps;
    // Share of the light that crosses a leaf and its colour, as for a tree canopy.
    float transmittedLight = 0;
    glm::vec3 transmittedTint{1};
    // Multiplies the colour where the back of a leaf faces the eye. One keeps the front colour.
    glm::vec3 backTint{1};
    float alphaCutoff = 0.5f; // The cut-out edge, also kept by the smaller mips.
    bool thicknessInAlpha = false;
    bool doubleSided = true;
};

struct CoverSurface {
    std::uint32_t side = 0; // Shared by every image of every page.
    std::vector<CoverPage> pages;

    // Zero for a part without a page, otherwise one-based so that zero keeps the drawn blades.
    [[nodiscard]] std::uint32_t slot(std::string_view part) const;
    // Video memory of every image with a full mip chain, in bytes.
    [[nodiscard]] std::size_t bytes(bool blockCompressed) const;
};

// Reads a surface.json (cover_kit_surface.v1) and its images. `scatterParts` are the scatter parts
// of the kit. Throws, naming the page, when a value, an image or a part does not fit.
CoverSurface LoadCoverSurface(std::string_view document,
                              std::string_view expectedSha256,
                              const std::set<std::string>& scatterParts,
                              const std::filesystem::path& directory);

} // namespace Luminumbra::Rendering
