#pragma once

// The trunk lines of the built-in trees, and the solid shapes of every tree's trunk. The mesh
// generator grows its trees round the same lines. Leaves and boughs never stop a body.

#include "../core/DeterministicRng.h"
#include "RockField.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>

#include <glm/glm.hpp>

namespace Luminumbra::World {

struct TrunkRecipe {
    std::uint64_t seed;
    float height; // of the trunk line
    float radius; // above the root flare
    float lean;
};
// Rounded, spreading and upright, in the order that the client draws them.
inline constexpr std::array<TrunkRecipe, 3> kGeneratedTrunks{{
    {11, 5.7f, .16f, .18f},
    {23, 5.0f, .18f, .34f},
    {37, 6.7f, .14f, .10f},
}};

inline constexpr std::uint64_t kTreeStream = 0x4c554d54524545ULL; // "LUMTREE"
inline constexpr int kTrunkSegments = 6;
struct TrunkLine {
    std::array<glm::vec3, kTrunkSegments + 1> points{};
    std::array<float, kTrunkSegments + 1> radius{};
};
// Takes the first draws of the tree's own stream.
[[nodiscard]] TrunkLine GrowTrunk(const TrunkRecipe& recipe,
                                  ::luminumbra::core::DeterministicRng& rng);
[[nodiscard]] float TrunkRadiusAt(const TrunkRecipe& recipe, float t);

// Thinner trunks belong to saplings, which a body pushes through.
inline constexpr float kSolidTrunkRadius = 0.06f;

// One shape for each built-in tree.
[[nodiscard]] RockShapes GeneratedTrunkShapes();
// The trunks of the trees that the packs' kit.json files list, in list order, measured from
// their coarsest trunk mesh. The packs must be verified already. Null without kit trees.
// Throws like LoadRockShapes.
[[nodiscard]] RockShapes LoadTrunkShapes(std::span<const std::filesystem::path> packs);

} // namespace Luminumbra::World
