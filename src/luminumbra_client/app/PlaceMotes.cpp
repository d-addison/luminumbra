#include "app/PlaceMotes.h"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <fstream>

namespace Luminumbra::Client::App {

using Rendering::EffectAnchor;
using Rendering::EffectSource;

void PlaceMotes::OfferLandmarks(Rendering::EffectAnchorSet& anchors,
                                std::span<const Rendering::Landmark> landmarks) {
    for (const auto& landmark : landmarks) {
        const glm::vec3 color = glm::max(landmark.light.color, glm::vec3(0.0f));
        const float peak = std::max({color.r, color.g, color.b});
        if (!(landmark.light.intensity > 0.0f) || !(peak > 0.0f)) {
            continue; // unlit
        }
        anchors.offer({.source = EffectSource::Landmark,
                       .parent = landmark.site,
                       .emitter = "landmark_motes.json",
                       .position = landmark.light.position,
                       .tint = color / peak});
    }
}

void PlaceMotes::offer_biomes(Rendering::EffectAnchorSet& anchors,
                              const std::filesystem::path& particle_data_root,
                              const glm::vec3& camera,
                              std::uint64_t world_seed,
                              const BiomeSampler& biome_at,
                              const BiomeName& name_of) {
    if (!m_table_loaded) {
        m_table_loaded = true;
        const auto path = particle_data_root / "biome_motes.json";
        const auto doc = nlohmann::json::parse(std::ifstream(path), nullptr, false);
        if (doc.is_object() && doc.contains("biomes") && doc["biomes"].is_object()) {
            for (const auto& [biome, file] : doc["biomes"].items()) {
                if (file.is_string()) {
                    m_table.emplace(biome, file.get<std::string>());
                }
            }
        } else {
            spdlog::warn("Biome motes disabled: cannot read {}", path.string());
        }
    }
    if (m_table.empty()) {
        return;
    }
    const glm::ivec2 cell(glm::floor(glm::vec2(camera.x, camera.z) / kBiomePitchM));
    if (!m_have_cell || m_cell != cell || m_world_seed != world_seed) {
        m_have_cell = true;
        m_cell = cell;
        m_world_seed = world_seed;
        m_patches.clear();
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                const glm::vec2 point =
                    (glm::vec2(cell + glm::ivec2(dx, dz)) + 0.5f) * kBiomePitchM;
                const std::uint8_t biome = biome_at(point.x, point.y);
                Patch& patch = m_patches[biome];
                patch.biome = biome;
                ++patch.points;
                patch.sum += point;
            }
        }
        for (auto& [biome, patch] : m_patches) {
            const auto entry = m_table.find(name_of(biome));
            patch.emitter = entry != m_table.end() ? entry->second : std::string();
        }
    }
    for (const auto& [biome, patch] : m_patches) {
        const glm::vec2 centre = patch.sum / static_cast<float>(patch.points);
        anchors.offer({.source = EffectSource::Biome,
                       .parent = biome,
                       .emitter = patch.emitter,
                       .position = {centre.x, camera.y, centre.y},
                       .strength = static_cast<float>(patch.points) / 9.0f});
    }
}

} // namespace Luminumbra::Client::App
