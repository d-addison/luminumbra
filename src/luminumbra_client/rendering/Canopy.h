#pragma once

#include "../app/WorldContentKit.h"
#include "Mesh.h"
#include "OctaImpostor.h"
#include "TreeLod.h"

#include <array>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>

namespace Luminumbra::Rendering {

struct CanopySource {
    const Client::App::PartSound* sound = nullptr;
    std::uint64_t site = 0;
    glm::vec3 position{};
    std::size_t level = 0;
};

// One complete authored tree. Placement and material keys remain stable when
// a separately admitted kit replaces the geometry behind those keys.
struct Canopy {
    static constexpr std::array<const char*, 3> roles{"trunk", "branches", "leaves"};
    static std::string Key(std::size_t role);

    std::string part;
    std::string digest;
    Client::App::PartSound sound; // Empty for a silent tree.
    std::shared_ptr<const Client::App::VariationSet> variation;
    std::vector<Client::App::PartSound> variationSounds;
    TreeLodConfig lod;
    std::array<std::size_t, 4> triangles{};
    std::array<float, 4> deviation{};
    float windStrength = 0;
    float windBound = 0;
    OctaImpostorGrid grid;
    glm::vec3 center{};
    float radius = 0;
    float impostorRange = 3000.f;
    glm::vec2 quadExtent{1}; // fraction of the original tile on each axis
    std::vector<std::uint8_t> reference;
    std::array<std::array<MeshPayload, 3>, 3> meshes; // [level][role]

    // The directory holds fresh processor output and the producer's lower-left
    // reference views. No file or JSON lookup after admission.
    static Canopy Compile(std::string_view document,
                          std::string_view expectedSha256,
                          const Client::App::WorldContentKit& kit,
                          const Client::App::PartSounds& sounds,
                          const std::filesystem::path& directory);

    void CheckLevels() const;
    // Compare the alpha read back from the actual bake at a common scale.
    // Returns the worst cell IoU. A single failed view refuses the whole set.
    double CheckViews(std::span<const std::uint8_t> rgba, std::size_t level) const;

    // One byte per texel for each side of the transition, at the same scale.
    double CheckSwitch(std::span<const std::uint8_t> nearMask,
                       std::span<const std::uint8_t> farMask,
                       std::size_t level) const;

    int select(float distance, float scale, bool atlas) const {
        const int level = SelectTreeLod(distance / std::max(1.f, scale), lod);
        return atlas ? level : std::min(level, 2);
    }
    CanopySource source(
        std::uint64_t site, glm::vec3 position, float distance, bool atlas, float scale = 1) const {
        const auto& donor = variation ? variationSounds.at(variation->selectIndex(site)) : sound;
        const auto* rustle = donor.soundId.empty() ? nullptr : &donor;
        return {rustle, site, position, static_cast<std::size_t>(select(distance, scale, atlas))};
    }
};
} // namespace Luminumbra::Rendering
