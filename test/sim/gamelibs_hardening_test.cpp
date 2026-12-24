// GAME LIBRARIES (pure, no entt): adversarial hardening for the difficulty profile.
// Probes endpoints, monotonicity and saturation; the profile is -ffp-contract=off
// bit-exact, so the comparisons use exact float equality.

#include <gtest/gtest.h>

#include "game/DifficultyProfile.h" // luminumbra::game

namespace {

namespace gm = ::luminumbra::game;

// ---------------------------------------------------------------------------
// DifficultyProfile (game/DifficultyProfile.h).
// ---------------------------------------------------------------------------

// Endpoints hit the authored relaxed/harsh bands exactly, and every multiplier
// stays strictly positive (no 0x knob) across the whole sweep.
TEST(GameLibsHardening, DifficultyEndpointsExactAndBandsPositive) {
    const gm::DifficultyParams relax = gm::DifficultyAt(0.0f);
    EXPECT_FLOAT_EQ(relax.growth_speed, gm::kRelaxGrowth);
    EXPECT_FLOAT_EQ(relax.mutation_rate, gm::kRelaxMutation);
    EXPECT_FLOAT_EQ(relax.disease_virulence, gm::kRelaxDisease);
    EXPECT_FLOAT_EQ(relax.fire_dryness, gm::kRelaxFire);
    EXPECT_FLOAT_EQ(relax.predator_speed, gm::kRelaxPredator);
    EXPECT_FLOAT_EQ(relax.forage_richness, gm::kRelaxForage);
    const gm::DifficultyParams harsh = gm::DifficultyAt(1.0f);
    EXPECT_FLOAT_EQ(harsh.growth_speed, gm::kHarshGrowth);
    EXPECT_FLOAT_EQ(harsh.mutation_rate, gm::kHarshMutation);
    EXPECT_FLOAT_EQ(harsh.disease_virulence, gm::kHarshDisease);
    EXPECT_FLOAT_EQ(harsh.fire_dryness, gm::kHarshFire);
    EXPECT_FLOAT_EQ(harsh.predator_speed, gm::kHarshPredator);
    EXPECT_FLOAT_EQ(harsh.forage_richness, gm::kHarshForage);
    for (int i = 0; i <= 100; ++i) {
        const gm::DifficultyParams p = gm::DifficultyAt(0.01f * static_cast<float>(i));
        for (float v : {p.growth_speed,
                        p.mutation_rate,
                        p.disease_virulence,
                        p.fire_dryness,
                        p.predator_speed,
                        p.forage_richness}) {
            ASSERT_GT(v, 0.0f);
        }
    }
}

// The rubric's monotone directions hold across the sweep: growth/forage fall with
// difficulty, the hazard knobs rise. Per-step monotone (non-strict, smoothstep has
// zero slope at the endpoints) and strictly separated end to end.
TEST(GameLibsHardening, DifficultyMonotonePerFieldAcrossSweep) {
    gm::DifficultyParams prev = gm::DifficultyAt(0.0f);
    for (int i = 1; i <= 100; ++i) {
        const gm::DifficultyParams p = gm::DifficultyAt(0.01f * static_cast<float>(i));
        ASSERT_LE(p.growth_speed, prev.growth_speed);
        ASSERT_LE(p.forage_richness, prev.forage_richness);
        ASSERT_GE(p.mutation_rate, prev.mutation_rate);
        ASSERT_GE(p.disease_virulence, prev.disease_virulence);
        ASSERT_GE(p.fire_dryness, prev.fire_dryness);
        ASSERT_GE(p.predator_speed, prev.predator_speed);
        prev = p;
    }
    EXPECT_LT(gm::DifficultyAt(1.0f).growth_speed, gm::DifficultyAt(0.0f).growth_speed);
    EXPECT_GT(gm::DifficultyAt(1.0f).predator_speed, gm::DifficultyAt(0.0f).predator_speed);
}

// Out-of-band inputs saturate to the endpoint bundles bit-exactly (clamped before
// any curve math), and the named presets match their documented anchors.
TEST(GameLibsHardening, DifficultySaturatesAndPresetsMatchAnchors) {
    auto eq = [](const gm::DifficultyParams& a, const gm::DifficultyParams& b) {
        EXPECT_EQ(a.growth_speed, b.growth_speed);
        EXPECT_EQ(a.mutation_rate, b.mutation_rate);
        EXPECT_EQ(a.disease_virulence, b.disease_virulence);
        EXPECT_EQ(a.fire_dryness, b.fire_dryness);
        EXPECT_EQ(a.predator_speed, b.predator_speed);
        EXPECT_EQ(a.forage_richness, b.forage_richness);
    };
    eq(gm::DifficultyAt(-3.0f), gm::DifficultyAt(0.0f));
    eq(gm::DifficultyAt(7.0f), gm::DifficultyAt(1.0f));
    eq(gm::PeacefulParams(), gm::DifficultyAt(gm::kPeaceful01));
    eq(gm::NormalParams(), gm::DifficultyAt(gm::kNormal01));
    eq(gm::HarshParams(), gm::DifficultyAt(gm::kHarsh01));
}

} // namespace
