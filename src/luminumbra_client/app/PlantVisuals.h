#pragma once

#include "rendering/MeshLod.h"
#include "rendering/passes/PlantProcgenPass.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {
struct MeshPayload;
}

namespace Luminumbra::Client::App {
struct WorldContentKit;

enum class BiomassBand : std::uint8_t {
    Grazed,
    Recovering,
    Healthy
};

// The cover profile owns the sound across all three silhouettes. Only the
// ground-cover patch requests playback, never the individual plant or leaf.
struct PlantProfile {
    std::string part;
    std::string soundId;
    glm::vec3 tint{0.19f, 0.34f, 0.11f};
    std::array<float, 3> scale{0.35f, 0.65f, 1.0f};
};

struct PlantVisuals {
    bool enabled = true;
    std::map<std::uint16_t, PlantProfile> profiles;
    bool load(const std::filesystem::path& scatterSet);

    struct Mesh {
        std::uint64_t signature = 0;
        std::vector<Rendering::PlantProcgenPass::Vertex> vertices;
        std::vector<std::uint32_t> indices;
    };
    // Live vertices are root-relative at the current growth stage. Their
    // original offsets and topology survive changes in standing biomass.
    struct LiveMesh : Mesh {
        std::uint64_t shape = 0;
        glm::vec3 root{};
        float scale = 1;
        std::uint32_t first = 0;
        int previousLod = -1;
    };
    // The content owner supplies validated static payloads keyed by source GLB.
    // Resolve once at bind time so frames only choose an instance and a level.
    void bind_variants(const WorldContentKit& kit,
                       const std::map<std::string, Rendering::MeshPayload>& meshes);
    struct Chain {
        std::vector<Mesh> meshes;
        std::vector<float> deviation;
    };
    std::map<std::uint16_t, std::vector<Chain>> variants;
    std::map<std::uint64_t, LiveMesh> applied;
    std::uint64_t uploadedScatter = 0;
    std::uint64_t nextId = 0;
};

} // namespace Luminumbra::Client::App
