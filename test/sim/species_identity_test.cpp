// Creature species identity: CreatureComponent carries a stable `species_id`
// (CreatureSpeciesId16 of the archetype name), set at spawn and inherited by offspring.
// The hash is pure, deterministic and nonzero; 0 is reserved for "unspecified".
#include <gtest/gtest.h>

#include <cstdint>

#include "components/CreatureComponents.h"

namespace {

namespace Components = Luminumbra::Components;

// ---------------------------------------------------------------------------
// CreatureSpeciesId16 — deterministic, nonzero, distinct names differ.
// ---------------------------------------------------------------------------
TEST(SpeciesIdentity, SpeciesIdIsDeterministicNonzeroAndDistinct) {
    const std::uint16_t a1 = Components::CreatureSpeciesId16("grovestrider");
    const std::uint16_t a2 = Components::CreatureSpeciesId16("grovestrider");
    const std::uint16_t b = Components::CreatureSpeciesId16("ridgeback_stalker");

    EXPECT_EQ(a1, a2) << "same name must hash to the same id (run==replay)";
    EXPECT_NE(a1, 0) << "0 is reserved for unspecified";
    EXPECT_NE(b, 0);
    EXPECT_NE(a1, b) << "distinct species must get distinct ids";
    // Empty/null names still avoid the reserved 0.
    EXPECT_NE(Components::CreatureSpeciesId16(""), 0);
    EXPECT_NE(Components::CreatureSpeciesId16(nullptr), 0);
}

} // namespace
