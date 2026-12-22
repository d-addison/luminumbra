#include "luminumbra_client/rendering/ShadowAtlasBudget.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using Luminumbra::Rendering::ShadowAtlasConfig;
using Luminumbra::Rendering::ShadowAtlasSelection;
using Luminumbra::Rendering::ShadowAtlasSelector;
using Luminumbra::Rendering::ShadowAtlasTile;
using Luminumbra::Rendering::ShadowCandidateLight;
using Luminumbra::Rendering::UnshadowedFallbackEntry;
using Luminumbra::Rendering::VerifyShadowAtlasSelection;

ShadowCandidateLight MakeSpotLight(std::uint32_t id,
                                   const glm::vec3& position,
                                   float radius = 12.0f,
                                   float intensity = 10.0f,
                                   bool casts_shadow = true) {
    ShadowCandidateLight light;
    light.id = id;
    light.is_spot = true;
    light.position = position;
    light.direction = glm::vec3(0.0f, -1.0f, 0.0f);
    light.radius = radius;
    light.intensity = intensity;
    light.casts_shadow = casts_shadow;
    return light;
}

ShadowCandidateLight MakePointLight(std::uint32_t id,
                                    const glm::vec3& position,
                                    float radius = 12.0f,
                                    float intensity = 10.0f,
                                    bool casts_shadow = true) {
    ShadowCandidateLight light;
    light.id = id;
    light.is_spot = false;
    light.position = position;
    light.direction = glm::vec3(0.0f, -1.0f, 0.0f);
    light.radius = radius;
    light.intensity = intensity;
    light.casts_shadow = casts_shadow;
    return light;
}

std::unordered_map<std::uint32_t, std::string>
FallbackReasonMap(const ShadowAtlasSelection& selection) {
    std::unordered_map<std::uint32_t, std::string> reasons;
    reasons.reserve(selection.unshadowed_fallbacks.size());
    for (const UnshadowedFallbackEntry& entry : selection.unshadowed_fallbacks) {
        reasons.emplace(entry.light_id, entry.reason);
    }
    return reasons;
}

std::vector<std::uint32_t> SortedShadowedIds(const ShadowAtlasSelection& selection) {
    std::vector<std::uint32_t> ids;
    ids.reserve(selection.tiles.size());
    for (const ShadowAtlasTile& tile : selection.tiles) {
        ids.push_back(tile.light_id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

struct TileSlotLayout {
    std::uint32_t light_id = 0u;
    std::uint32_t x = 0u;
    std::uint32_t y = 0u;
    std::uint32_t size = 0u;
    std::uint32_t face_count = 1u;

    bool operator==(const TileSlotLayout&) const = default;
};

std::vector<TileSlotLayout> ExtractSlotLayouts(const ShadowAtlasSelection& selection) {
    std::vector<TileSlotLayout> layouts;
    layouts.reserve(selection.tiles.size());
    for (const ShadowAtlasTile& tile : selection.tiles) {
        layouts.push_back(
            TileSlotLayout{tile.light_id, tile.x, tile.y, tile.size, tile.face_count});
    }
    return layouts;
}

struct JitterStabilityStats {
    std::uint32_t membership_swaps = 0u;
    std::uint32_t slot_layout_swaps = 0u;
    ShadowAtlasSelection final_selection;
};

JitterStabilityStats RunCameraJitterSequence(float hysteresis_bonus,
                                             std::span<const ShadowCandidateLight> candidates,
                                             ShadowAtlasSelector& selector) {
    const glm::vec3 base_pos(0.0f, 0.0f, 0.0f);
    const glm::vec3 base_fwd(0.0f, 0.0f, -1.0f);
    ShadowAtlasConfig cfg;
    cfg.atlas_width = 2048u;
    cfg.atlas_height = 2048u;
    cfg.max_shadowed_lights = 4u;
    cfg.min_tile_size = 256u;
    cfg.max_tile_size = 512u;
    cfg.hysteresis_bonus = hysteresis_bonus;
    selector = ShadowAtlasSelector(cfg);

    JitterStabilityStats stats;
    const ShadowAtlasSelection previous = selector.select(base_pos, base_fwd, candidates);
    EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, previous, candidates));

    std::vector<std::uint32_t> prev_ids = SortedShadowedIds(previous);
    std::vector<TileSlotLayout> prev_layouts = ExtractSlotLayouts(previous);

    for (std::uint32_t frame = 1u; frame <= 24u; ++frame) {
        const float sign = (frame % 2u == 1u) ? 1.0f : -1.0f;
        const glm::vec3 jitter_pos = base_pos + glm::vec3(sign * 0.35f, 0.0f, 0.0f);
        const glm::vec3 jitter_fwd = glm::normalize(base_fwd + glm::vec3(sign * 0.03f, 0.0f, 0.0f));
        const ShadowAtlasSelection current = selector.select(jitter_pos, jitter_fwd, candidates);
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, current, candidates)) << "frame " << frame;

        const std::vector<std::uint32_t> curr_ids = SortedShadowedIds(current);
        const std::vector<TileSlotLayout> curr_layouts = ExtractSlotLayouts(current);
        if (curr_ids != prev_ids) {
            ++stats.membership_swaps;
        }
        if (curr_layouts != prev_layouts) {
            ++stats.slot_layout_swaps;
        }
        prev_ids = curr_ids;
        prev_layouts = curr_layouts;
        stats.final_selection = current;
    }
    return stats;
}

TEST(ShadowAtlasBudget, EnforcesFixedLightCapAndRecordsAllUnshadowedFallbacks) {
    ShadowAtlasConfig cfg;
    cfg.atlas_width = 2048u;
    cfg.atlas_height = 2048u;
    cfg.max_shadowed_lights = 4u;
    cfg.min_tile_size = 256u;
    cfg.max_tile_size = 512u;

    const std::vector<ShadowCandidateLight> candidates{
        MakeSpotLight(10u, glm::vec3(0.0f, 0.0f, -4.0f), 15.0f, 12.0f, true),
        MakeSpotLight(11u, glm::vec3(-1.0f, 0.0f, -5.0f), 14.0f, 11.0f, true),
        MakeSpotLight(12u, glm::vec3(1.0f, 0.0f, -6.0f), 13.0f, 10.0f, true),
        MakePointLight(13u, glm::vec3(0.0f, 1.0f, -7.0f), 12.0f, 9.0f, true),
        MakeSpotLight(14u, glm::vec3(0.0f, 0.0f, -20.0f), 10.0f, 5.0f, true),
        MakeSpotLight(15u, glm::vec3(4.0f, 0.0f, -25.0f), 10.0f, 4.0f, true),
        MakePointLight(16u, glm::vec3(-4.0f, 0.0f, -30.0f), 8.0f, 3.0f, true),
        MakeSpotLight(17u, glm::vec3(0.0f, 0.0f, 25.0f), 8.0f, 2.0f, true),
        MakeSpotLight(18u, glm::vec3(0.0f, 0.0f, -2.0f), 20.0f, 50.0f, false),
        MakePointLight(19u, glm::vec3(0.5f, 0.0f, -3.0f), 20.0f, 40.0f, false),
    };

    ShadowAtlasSelector selector(cfg);
    const ShadowAtlasSelection sel =
        selector.select(glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), candidates);

    EXPECT_TRUE(sel.budget_respected);
    EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel, candidates));
    EXPECT_EQ(sel.tiles.size(), 4u);
    EXPECT_EQ(sel.unshadowed_fallbacks.size(), 6u);
    EXPECT_EQ(sel.total_texels, 2048ULL * 2048ULL);
    EXPECT_LE(sel.used_texels, sel.total_texels);

    const std::vector<std::uint32_t> expected_shadowed{10u, 11u, 12u, 13u};
    EXPECT_EQ(SortedShadowedIds(sel), expected_shadowed);

    const auto reasons = FallbackReasonMap(sel);
    for (const std::uint32_t id : {14u, 15u, 16u, 17u}) {
        const auto it = reasons.find(id);
        ASSERT_NE(it, reasons.end()) << "missing fallback entry for light " << id;
        EXPECT_EQ(it->second, "shadow atlas light budget exceeded");
    }
    for (const std::uint32_t id : {18u, 19u}) {
        const auto it = reasons.find(id);
        ASSERT_NE(it, reasons.end()) << "missing fallback entry for non-shadow light " << id;
        EXPECT_EQ(it->second, "light does not cast shadows");
    }
}

TEST(ShadowAtlasBudget, EnforcesPixelBudgetAndStepsDownTileSizeBeforeFallback) {
    // Part 1: Tight atlas where pixel budget caps shadows below max_shadowed_lights.
    {
        ShadowAtlasConfig cfg;
        cfg.atlas_width = 512u;
        cfg.atlas_height = 512u;
        cfg.max_shadowed_lights = 8u;
        cfg.min_tile_size = 256u;
        cfg.max_tile_size = 256u;

        std::vector<ShadowCandidateLight> candidates;
        for (std::uint32_t i = 0u; i < 6u; ++i) {
            const float z = -4.0f - static_cast<float>(i) * 2.0f;
            candidates.push_back(MakeSpotLight(100u + i, glm::vec3(0.0f, 0.0f, z), 12.0f, 10.0f));
        }

        ShadowAtlasSelector selector(cfg);
        const ShadowAtlasSelection sel =
            selector.select(glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), candidates);

        EXPECT_TRUE(sel.budget_respected);
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel, candidates));
        EXPECT_EQ(sel.tiles.size(), 4u);
        EXPECT_EQ(sel.used_texels, 512ULL * 512ULL);
        EXPECT_EQ(sel.total_texels, 512ULL * 512ULL);
        EXPECT_EQ(sel.unshadowed_fallbacks.size(), 2u);

        const auto reasons = FallbackReasonMap(sel);
        for (const std::uint32_t id : {104u, 105u}) {
            const auto it = reasons.find(id);
            ASSERT_NE(it, reasons.end());
            EXPECT_EQ(it->second, "shadow atlas pixel budget exceeded");
        }
    }

    // Part 2: Point cubemap tiles (3x2 faces) step down to fit alongside spot
    // tiles, and an additional point light overflows explicitly into fallback.
    {
        ShadowAtlasConfig cfg;
        cfg.atlas_width = 1024u;
        cfg.atlas_height = 1024u;
        cfg.max_shadowed_lights = 5u;
        cfg.min_tile_size = 256u;
        cfg.max_tile_size = 512u;

        const std::vector<ShadowCandidateLight> candidates{
            MakePointLight(1u, glm::vec3(0.0f, 0.0f, -3.0f), 14.0f, 20.0f),
            MakePointLight(2u, glm::vec3(0.0f, 0.0f, -4.0f), 14.0f, 18.0f),
            MakeSpotLight(3u, glm::vec3(0.0f, 0.0f, -5.0f), 12.0f, 12.0f),
            MakeSpotLight(4u, glm::vec3(0.0f, 0.0f, -6.0f), 12.0f, 11.0f),
            MakePointLight(5u, glm::vec3(0.0f, 0.0f, -12.0f), 10.0f, 6.0f),
        };

        ShadowAtlasSelector selector(cfg);
        const ShadowAtlasSelection sel =
            selector.select(glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), candidates);

        EXPECT_TRUE(sel.budget_respected);
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel, candidates));
        EXPECT_EQ(sel.tiles.size(), 4u);
        EXPECT_EQ(sel.unshadowed_fallbacks.size(), 1u);

        for (const ShadowAtlasTile& tile : sel.tiles) {
            if (tile.light_id == 1u || tile.light_id == 2u) {
                EXPECT_EQ(tile.face_count, 6u);
                EXPECT_EQ(tile.size, 256u);
                EXPECT_EQ(tile.footprint_width(), 768u);
                EXPECT_EQ(tile.footprint_height(), 512u);
            } else {
                EXPECT_EQ(tile.face_count, 1u);
                EXPECT_EQ(tile.size, 256u);
            }
        }

        const auto reasons = FallbackReasonMap(sel);
        const auto it = reasons.find(5u);
        ASSERT_NE(it, reasons.end());
        EXPECT_EQ(it->second, "shadow atlas pixel budget exceeded");
    }
}

TEST(ShadowAtlasBudget, HysteresisPreventsFlickeringUnderSmallCameraMotion) {
    // 3 bright close anchor lights always occupy slots 1..3; lights 4 and 5 sit
    // at symmetric equal-priority boundary positions competing for slot 4.
    const std::vector<ShadowCandidateLight> candidates{
        MakeSpotLight(1u, glm::vec3(-1.0f, 0.0f, -5.0f), 12.0f, 50.0f),
        MakeSpotLight(2u, glm::vec3(0.0f, 0.0f, -5.0f), 12.0f, 50.0f),
        MakeSpotLight(3u, glm::vec3(1.0f, 0.0f, -5.0f), 12.0f, 50.0f),
        MakeSpotLight(4u, glm::vec3(-2.0f, 0.0f, -10.0f), 12.0f, 10.0f),
        MakeSpotLight(5u, glm::vec3(2.0f, 0.0f, -10.0f), 12.0f, 10.0f),
        MakeSpotLight(6u, glm::vec3(0.0f, 0.0f, -25.0f), 12.0f, 10.0f),
    };

    // Negative control (red-before): hysteresis disabled causes continuous
    // shadow membership and slot flickering under small camera jitter.
    ShadowAtlasSelector no_hysteresis_selector;
    const JitterStabilityStats without_hysteresis =
        RunCameraJitterSequence(0.0f, candidates, no_hysteresis_selector);
    EXPECT_GT(without_hysteresis.membership_swaps, 10u);
    EXPECT_GT(without_hysteresis.slot_layout_swaps, 10u);

    // Positive control (green-after): hysteresis enabled eliminates all shadow
    // slot and membership flickering across the exact same jitter sequence.
    ShadowAtlasSelector hysteresis_selector;
    const JitterStabilityStats with_hysteresis =
        RunCameraJitterSequence(0.25f, candidates, hysteresis_selector);
    EXPECT_EQ(with_hysteresis.membership_swaps, 0u);
    EXPECT_EQ(with_hysteresis.slot_layout_swaps, 0u);
    EXPECT_EQ(SortedShadowedIds(with_hysteresis.final_selection),
              (std::vector<std::uint32_t>{1u, 2u, 3u, 4u}));

    // Genuine large camera motion toward light 5 must still cleanly overtake
    // the hysteresis margin rather than locking slot 4 forever.
    const glm::vec3 moved_pos(2.0f, 0.0f, -8.0f);
    const glm::vec3 moved_fwd = glm::normalize(glm::vec3(0.707f, 0.0f, -0.707f));
    const ShadowAtlasSelection after_move =
        hysteresis_selector.select(moved_pos, moved_fwd, candidates);
    EXPECT_TRUE(VerifyShadowAtlasSelection(hysteresis_selector.config(), after_move, candidates));

    const std::vector<std::uint32_t> after_move_ids = SortedShadowedIds(after_move);
    EXPECT_TRUE(std::binary_search(after_move_ids.begin(), after_move_ids.end(), 5u));
    EXPECT_FALSE(std::binary_search(after_move_ids.begin(), after_move_ids.end(), 4u));
}

TEST(ShadowAtlasBudget, SelectionIsPermutationDeterministic) {
    ShadowAtlasConfig cfg;
    cfg.atlas_width = 2048u;
    cfg.atlas_height = 2048u;
    cfg.max_shadowed_lights = 5u;
    cfg.min_tile_size = 256u;
    cfg.max_tile_size = 512u;
    cfg.hysteresis_bonus = 0.25f;

    const std::vector<ShadowCandidateLight> canonical_candidates{
        MakeSpotLight(101u, glm::vec3(-2.0f, 0.0f, -6.0f), 12.0f, 10.0f, true),
        MakeSpotLight(102u, glm::vec3(2.0f, 0.0f, -6.0f), 12.0f, 10.0f, true),
        MakePointLight(103u, glm::vec3(0.0f, 1.0f, -7.0f), 14.0f, 12.0f, true),
        MakeSpotLight(104u, glm::vec3(-3.0f, 0.0f, -9.0f), 11.0f, 9.0f, true),
        MakeSpotLight(105u, glm::vec3(3.0f, 0.0f, -9.0f), 11.0f, 9.0f, true),
        MakePointLight(106u, glm::vec3(0.0f, 0.0f, -12.0f), 10.0f, 8.0f, true),
        MakeSpotLight(107u, glm::vec3(-5.0f, 0.0f, -15.0f), 10.0f, 7.0f, true),
        MakeSpotLight(108u, glm::vec3(5.0f, 0.0f, -15.0f), 10.0f, 7.0f, true),
        MakeSpotLight(109u, glm::vec3(0.0f, 0.0f, -3.0f), 12.0f, 20.0f, false),
        MakePointLight(110u, glm::vec3(0.0f, 0.0f, -4.0f), 0.0f, 10.0f, true),
    };

    const glm::vec3 frame0_pos(0.0f, 0.0f, 0.0f);
    const glm::vec3 frame0_fwd(0.0f, 0.0f, -1.0f);
    const glm::vec3 frame1_pos(0.25f, 0.0f, -0.5f);
    const glm::vec3 frame1_fwd = glm::normalize(glm::vec3(0.05f, 0.0f, -1.0f));

    ShadowAtlasSelector ref_selector(cfg);
    const ShadowAtlasSelection ref_frame0 =
        ref_selector.select(frame0_pos, frame0_fwd, canonical_candidates);
    const ShadowAtlasSelection ref_frame1 =
        ref_selector.select(frame1_pos, frame1_fwd, canonical_candidates);
    ASSERT_TRUE(VerifyShadowAtlasSelection(cfg, ref_frame0, canonical_candidates));
    ASSERT_TRUE(VerifyShadowAtlasSelection(cfg, ref_frame1, canonical_candidates));

    std::mt19937 rng(0x5A70A71Au);
    for (std::uint32_t trial = 0u; trial < 16u; ++trial) {
        std::vector<ShadowCandidateLight> permuted = canonical_candidates;
        if (trial == 0u) {
            std::reverse(permuted.begin(), permuted.end());
        } else {
            std::shuffle(permuted.begin(), permuted.end(), rng);
        }

        ShadowAtlasSelector selector(cfg);
        const ShadowAtlasSelection got_frame0 = selector.select(frame0_pos, frame0_fwd, permuted);
        const ShadowAtlasSelection got_frame1 = selector.select(frame1_pos, frame1_fwd, permuted);

        EXPECT_EQ(got_frame0.deterministic_hash(), ref_frame0.deterministic_hash())
            << "trial " << trial;
        EXPECT_EQ(got_frame0.tiles, ref_frame0.tiles) << "trial " << trial;
        EXPECT_EQ(got_frame0.unshadowed_fallbacks, ref_frame0.unshadowed_fallbacks)
            << "trial " << trial;

        EXPECT_EQ(got_frame1.deterministic_hash(), ref_frame1.deterministic_hash())
            << "trial " << trial;
        EXPECT_EQ(got_frame1.tiles, ref_frame1.tiles) << "trial " << trial;
        EXPECT_EQ(got_frame1.unshadowed_fallbacks, ref_frame1.unshadowed_fallbacks)
            << "trial " << trial;
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, got_frame1, permuted));
    }

    // Negative control: mutating tile placement or fallback metadata changes
    // the deterministic hash.
    ShadowAtlasSelection mutated = ref_frame0;
    ASSERT_FALSE(mutated.tiles.empty());
    mutated.tiles[0].x += 1u;
    EXPECT_NE(mutated.deterministic_hash(), ref_frame0.deterministic_hash());
}

TEST(ShadowAtlasBudget, ValidatorRejectsOverCapSelection) {
    ShadowAtlasConfig cfg;
    cfg.atlas_width = 1024u;
    cfg.atlas_height = 1024u;
    cfg.max_shadowed_lights = 2u;
    cfg.min_tile_size = 256u;
    cfg.max_tile_size = 256u;

    ShadowAtlasSelection sel;
    sel.total_texels = 1024ULL * 1024ULL;
    sel.tiles = {
        ShadowAtlasTile{1u, 0u, 0u, 256u, 1u, 10.0f},
        ShadowAtlasTile{2u, 256u, 0u, 256u, 1u, 9.0f},
        ShadowAtlasTile{3u, 512u, 0u, 256u, 1u, 8.0f},
    };
    sel.used_texels = 3ULL * 256ULL * 256ULL;
    sel.budget_respected = true;

    // Red-before: 3 tiles exceeds max_shadowed_lights == 2.
    EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, sel));

    // Green-after: dropping the 3rd tile into unshadowed_fallbacks restores validity.
    sel.tiles.pop_back();
    sel.unshadowed_fallbacks.push_back(
        UnshadowedFallbackEntry{3u, "shadow atlas light budget exceeded"});
    sel.used_texels = 2ULL * 256ULL * 256ULL;
    EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel));
}

TEST(ShadowAtlasBudget, ValidatorRejectsOverlappingSpotAndPointTiles) {
    ShadowAtlasConfig cfg;
    cfg.atlas_width = 1024u;
    cfg.atlas_height = 1024u;
    cfg.max_shadowed_lights = 4u;
    cfg.min_tile_size = 256u;
    cfg.max_tile_size = 512u;

    // Spot-spot overlap red-before / green-after.
    {
        ShadowAtlasSelection sel;
        sel.total_texels = 1024ULL * 1024ULL;
        sel.tiles = {
            ShadowAtlasTile{1u, 0u, 0u, 512u, 1u, 10.0f},
            ShadowAtlasTile{2u, 256u, 256u, 512u, 1u, 9.0f},
        };
        sel.used_texels = 2ULL * 512ULL * 512ULL;
        sel.budget_respected = true;
        EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, sel));

        sel.tiles[1].x = 512u;
        sel.tiles[1].y = 0u;
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel));
    }

    // Point (3x2 face grid: 768x512) vs spot overlap red-before / green-after.
    {
        ShadowAtlasSelection sel;
        sel.total_texels = 1024ULL * 1024ULL;
        sel.tiles = {
            ShadowAtlasTile{10u, 0u, 0u, 256u, 6u, 10.0f},
            ShadowAtlasTile{11u, 512u, 0u, 256u, 1u, 9.0f},
        };
        sel.used_texels = 6ULL * 256ULL * 256ULL + 256ULL * 256ULL;
        sel.budget_respected = true;
        EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, sel));

        sel.tiles[1].x = 768u;
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel));
    }
}

TEST(ShadowAtlasBudget, ValidatorRejectsOutOfBoundsAndFallbackCoverageViolations) {
    ShadowAtlasConfig cfg;
    cfg.atlas_width = 512u;
    cfg.atlas_height = 512u;
    cfg.max_shadowed_lights = 4u;
    cfg.min_tile_size = 256u;
    cfg.max_tile_size = 256u;

    const std::vector<ShadowCandidateLight> candidates{
        MakeSpotLight(1u, glm::vec3(0.0f, 0.0f, -5.0f), 10.0f, 10.0f, true),
        MakeSpotLight(2u, glm::vec3(0.0f, 0.0f, -6.0f), 10.0f, 10.0f, false),
    };

    ShadowAtlasSelection valid;
    valid.total_texels = 512ULL * 512ULL;
    valid.tiles = {ShadowAtlasTile{1u, 0u, 0u, 256u, 1u, 5.0f}};
    valid.unshadowed_fallbacks = {UnshadowedFallbackEntry{2u, "light does not cast shadows"}};
    valid.used_texels = 256ULL * 256ULL;
    valid.budget_respected = true;
    ASSERT_TRUE(VerifyShadowAtlasSelection(cfg, valid, candidates));

    // Out-of-bounds tile.
    ShadowAtlasSelection oob = valid;
    oob.tiles[0].x = 300u;
    EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, oob));

    // Corrupted texel accounting.
    ShadowAtlasSelection bad_texels = valid;
    bad_texels.used_texels += 1u;
    EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, bad_texels));

    // Empty fallback reason.
    ShadowAtlasSelection empty_reason = valid;
    empty_reason.unshadowed_fallbacks[0].reason.clear();
    EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, empty_reason));

    // Duplicate ID in both tiles and fallbacks.
    ShadowAtlasSelection duplicate_id = valid;
    duplicate_id.unshadowed_fallbacks.push_back(UnshadowedFallbackEntry{1u, "duplicate"});
    EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, duplicate_id));

    // Silently dropped candidate (omitted from both tiles and fallbacks).
    ShadowAtlasSelection dropped_candidate = valid;
    dropped_candidate.unshadowed_fallbacks.clear();
    EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, dropped_candidate, candidates));

    // Non-shadow-casting light erroneously assigned a tile.
    ShadowAtlasSelection non_caster_tiled = valid;
    non_caster_tiled.tiles.push_back(ShadowAtlasTile{2u, 256u, 0u, 256u, 1u, 4.0f});
    non_caster_tiled.unshadowed_fallbacks.clear();
    non_caster_tiled.used_texels = 2ULL * 256ULL * 256ULL;
    EXPECT_FALSE(VerifyShadowAtlasSelection(cfg, non_caster_tiled, candidates));
}

TEST(ShadowAtlasBudget, HandlesEmptyZeroCapAndNonFiniteInputsGracefully) {
    ShadowAtlasConfig cfg;
    cfg.atlas_width = 1024u;
    cfg.atlas_height = 1024u;
    cfg.max_shadowed_lights = 4u;
    cfg.min_tile_size = 256u;
    cfg.max_tile_size = 512u;

    // Empty input.
    {
        ShadowAtlasSelector selector(cfg);
        const std::vector<ShadowCandidateLight> empty;
        const ShadowAtlasSelection sel =
            selector.select(glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, -1.0f), empty);
        EXPECT_TRUE(sel.tiles.empty());
        EXPECT_TRUE(sel.unshadowed_fallbacks.empty());
        EXPECT_EQ(sel.used_texels, 0u);
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel, empty));
    }

    // Zero light cap.
    {
        ShadowAtlasConfig zero_cap = cfg;
        zero_cap.max_shadowed_lights = 0u;
        ShadowAtlasSelector selector(zero_cap);
        const std::vector<ShadowCandidateLight> candidates{
            MakeSpotLight(1u, glm::vec3(0.0f, 0.0f, -4.0f)),
        };
        const ShadowAtlasSelection sel =
            selector.select(glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, -1.0f), candidates);
        EXPECT_TRUE(sel.tiles.empty());
        ASSERT_EQ(sel.unshadowed_fallbacks.size(), 1u);
        EXPECT_EQ(sel.unshadowed_fallbacks[0].reason, "shadow atlas light budget exceeded");
        EXPECT_TRUE(VerifyShadowAtlasSelection(zero_cap, sel, candidates));
    }

    // Non-finite camera vectors and degenerate light attributes.
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const std::vector<ShadowCandidateLight> candidates{
            MakeSpotLight(1u, glm::vec3(0.0f, 0.0f, -5.0f), 10.0f, 8.0f, true),
            MakeSpotLight(2u, glm::vec3(nan, 0.0f, -5.0f), 10.0f, 8.0f, true),
            MakeSpotLight(3u, glm::vec3(0.0f, 0.0f, -5.0f), 0.0f, 8.0f, true),
            MakeSpotLight(4u, glm::vec3(0.0f, 0.0f, -5.0f), 10.0f, -1.0f, true),
        };
        ShadowAtlasSelector selector(cfg);
        const ShadowAtlasSelection sel =
            selector.select(glm::vec3(nan, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, 0.0f), candidates);
        EXPECT_TRUE(VerifyShadowAtlasSelection(cfg, sel, candidates));
        ASSERT_EQ(sel.tiles.size(), 1u);
        EXPECT_EQ(sel.tiles[0].light_id, 1u);
        EXPECT_TRUE(std::isfinite(sel.tiles[0].priority_score));
        EXPECT_EQ(sel.unshadowed_fallbacks.size(), 3u);
    }
}

} // namespace
