#pragma once

// Motes that belong to a place: a soft glow around lit landmarks, and pollen,
// dust or frost by biome. Reads world state only.

#include "rendering/EffectAnchors.h"
#include "rendering/Landmarks.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <glm/glm.hpp>
#include <map>
#include <span>
#include <string>

namespace Luminumbra::Client::App {

class PlaceMotes {
public:
    // Biomes are read on a 3 x 3 grid of this pitch around the camera.
    static constexpr float kBiomePitchM = 16.0f;

    using BiomeSampler = std::function<std::uint8_t(float x, float z)>;
    using BiomeName = std::function<std::string(std::uint8_t)>;

    // One anchor per lit landmark, coloured by its light.
    static void OfferLandmarks(Rendering::EffectAnchorSet& anchors,
                               std::span<const Rendering::Landmark> landmarks);

    // One anchor per biome around the camera, as strong as its share of the
    // grid. The biome-to-file table is `biome_motes.json` in the particle folder;
    // a biome without an entry keeps only the ambient motes.
    void offer_biomes(Rendering::EffectAnchorSet& anchors,
                      const std::filesystem::path& particle_data_root,
                      const glm::vec3& camera,
                      std::uint64_t world_seed,
                      const BiomeSampler& biome_at,
                      const BiomeName& name_of);

private:
    struct Patch {
        std::uint8_t biome = 0;
        int points = 0;
        glm::vec2 sum{0.0f};
        std::string emitter;
    };
    bool m_table_loaded = false;
    std::map<std::string, std::string> m_table;
    // Biomes are generated and fixed, so the grid is read once per cell.
    bool m_have_cell = false;
    std::uint64_t m_world_seed = 0;
    glm::ivec2 m_cell{0};
    std::map<std::uint8_t, Patch> m_patches;
};

} // namespace Luminumbra::Client::App
