#pragma once

// Where loose props stand in a new world. A pure function of the world seed and the 32 m
// cell, so every machine finds the same prop at the same place without saving it.

#include "PropKinds.h"
#include "RockSites.h"

#include <compare>
#include <cstdint>
#include <vector>

namespace Luminumbra::World {

inline constexpr double kPropCellSize = 32.0;

// A prop that nobody has touched.
struct PropSite {
    std::uint64_t id = 0;
    std::uint64_t kind = 0;
    glm::dvec3 position{0.0}; // of the shape's origin
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    double ground = 0; // height of the ground below it
};

// Ids name a cell, an ordinal in it and a piece, so that they need no counter.
inline constexpr std::uint64_t kPropIdMarker = std::uint64_t{1} << 56;
[[nodiscard]] std::uint64_t PropId(std::int32_t cell_x, std::int32_t cell_z, unsigned ordinal);
[[nodiscard]] std::uint64_t PropPieceId(std::uint64_t whole, std::size_t piece); // from 1
[[nodiscard]] std::size_t PropPieceOf(std::uint64_t id);                         // 0: whole
[[nodiscard]] std::uint64_t PropWholeOf(std::uint64_t id);
[[nodiscard]] bool ValidPropId(std::uint64_t id);

struct PropCell {
    std::int32_t x = 0;
    std::int32_t z = 0;
    auto operator<=>(const PropCell&) const = default;
};
[[nodiscard]] PropCell PropCellAt(double x, double z);
[[nodiscard]] PropCell PropCellOf(std::uint64_t id);

// The props of one cell in id order. `rules` keeps the spawn free. Thread-safe.
[[nodiscard]] std::vector<PropSite> PropSites(std::uint64_t seed,
                                              const PropCatalog& catalog,
                                              const RockSiteRules& rules,
                                              const ScatterQueries& queries,
                                              PropCell cell);

// Turns the up axis onto a unit normal that points mostly up.
[[nodiscard]] glm::dquat PropTilt(const glm::dvec3& normal);

} // namespace Luminumbra::World
