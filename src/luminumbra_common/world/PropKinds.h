#pragma once

// The loose props that a world can hold: what each one weighs, how it collides and into
// which pieces it breaks. Kits name them in the "props" role of kit.json
// (docs/parts-library.md); without such a kit the engine has a crate, a barrel and a pot.

#include "../systems/PropIsland.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace Luminumbra::Materials {
class PhysicalMaterialRegistry;
}

namespace Luminumbra::World {

// One rigid shape. Positions are relative to the origin of the shape, in metres.
struct PropShape {
    std::string key; // names the solver material row of this shape
    std::vector<Systems::PropSolid> solids;
    Systems::PropMaterial row{};
    std::uint32_t mass_g = 0;
    glm::vec3 low{0.0f}; // bounds
    glm::vec3 high{0.0f};
    glm::vec3 center{0.0f}; // of mass
    float reach = 0;        // no point is farther than this from the centre of mass
    float max_spin = 0;     // rad/s that the solver accepts

    [[nodiscard]] double Kilograms() const {
        return mass_g / 1000.0;
    }
};

// Where a piece sits in the whole prop.
struct PropPiece {
    glm::vec3 offset{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    PropShape shape;
};

struct PropKind {
    std::string part;
    std::uint64_t key = 0;   // of the part id, never zero
    std::string material_id; // of data/common/physical_materials.json
    PropShape whole;
    // At most kMaxPropPieces, with exactly the mass of the whole. Empty: never breaks.
    std::vector<PropPiece> pieces;
    // Joules of blows that break it. It cracks at half of them.
    double toughness_j = 0;

    [[nodiscard]] const PropShape* Shape(std::size_t piece) const; // 0 is the whole
};

inline constexpr std::size_t kMaxPropPieces = 8;

struct PropCatalog {
    std::vector<PropKind> kinds; // ascending by key
    Systems::PropMaterial soil{};
    Systems::PropMaterial stone{};
    // Zero for the engine's own kinds, which every build has.
    std::uint64_t digest = 0;

    [[nodiscard]] const PropKind* Find(std::uint64_t key) const;
    // Rows for Systems::PropIsland: every shape key, kPropSoil and kPropRock.
    [[nodiscard]] Systems::ResolvePropMaterial Materials() const;
};
inline constexpr std::string_view kPropSoil = "soil";
inline constexpr std::string_view kPropRock = "stone";
using PropKinds = std::shared_ptr<const PropCatalog>;

[[nodiscard]] std::uint64_t PropKindKey(std::string_view part);

// The kinds that the packs name, or the engine's own when none does. Throws
// std::runtime_error or std::invalid_argument when a pack is damaged.
[[nodiscard]] PropKinds LoadPropKinds(std::span<const std::filesystem::path> packs,
                                      const Materials::PhysicalMaterialRegistry& materials);

// The kinds of every kit installed below a runtime root. Null, and so a world without loose
// props, when the root has no physical materials.
[[nodiscard]] PropKinds InstalledPropKinds(const std::filesystem::path& root);

} // namespace Luminumbra::World
