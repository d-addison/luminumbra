// deterministic thermal+hydraulic erosion kernel tests.
//
// Pins the three load-bearing properties before this feeds a world_hash bump:
//   1. DETERMINISM: same input + params -> bit-identical offset.
//   2. The reference slope has identical offsets for both tested halo widths.
//      On irregular ground, compare crops of the same padded grid so the
//      two runs see exactly the same boundary conditions.
//   3. The kernel produces non-trivial, bounded relief on steep terrain.

#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

#include "world/HydraulicErosion.h"

namespace {

using Luminumbra::World::BakeHydraulicErosion;
using Luminumbra::World::HydroErosionParams;

// Build a padded height field. Interior cell (i,j) in [0,n) maps to world (i,j)
// for ANY halo, so the same interior + surrounding heights are presented at
// every halo -> the interior offset must be halo-independent. A tall pyramid
// (slope 3 m/cell, well above the 1.2 m talus) gives the kernel steep terrain to
// erode, plus a gentle tilt to drive hydraulic flow.
std::vector<float> BuildHeights(int n, int halo) {
    const int m = n + 2 * halo;
    std::vector<float> h(static_cast<std::size_t>(m) * static_cast<std::size_t>(m), 0.0f);
    const float cx = static_cast<float>(n) * 0.5f;
    const float cz = static_cast<float>(n) * 0.5f;
    for (int z = 0; z < m; ++z) {
        for (int x = 0; x < m; ++x) {
            const float wx = static_cast<float>(x - halo);
            const float wz = static_cast<float>(z - halo);
            const float dist = std::fabs(wx - cx) + std::fabs(wz - cz);
            const float peak = std::max(0.0f, 80.0f - 3.0f * dist);
            h[static_cast<std::size_t>(z) * static_cast<std::size_t>(m) +
              static_cast<std::size_t>(x)] = peak + 0.1f * wx;
        }
    }
    return h;
}

TEST(HydraulicErosion, IsDeterministic) {
    HydroErosionParams params;
    const int n = 32;
    const int halo = params.iterations + 8;
    const std::vector<float> heights = BuildHeights(n, halo);
    std::vector<float> a, b;
    BakeHydraulicErosion(heights, n, halo, params, a);
    BakeHydraulicErosion(heights, n, halo, params, b);
    ASSERT_EQ(a.size(), b.size());
    EXPECT_EQ(a, b) << "erosion bake is non-deterministic";
}

// Test-only full-sweep reference matching the original uncropped [1, m - 1)
// kernel, used to pin both bit-identical outputs and actual visit reduction.
std::size_t ReferenceFullSweepBakeHydraulicErosion(const std::vector<float>& heights,
                                                   int n,
                                                   int halo,
                                                   const HydroErosionParams& p,
                                                   std::vector<float>& out_offset) {
    const int m = n + 2 * halo;
    const std::size_t cells = static_cast<std::size_t>(m) * static_cast<std::size_t>(m);
    std::vector<float> h = heights;
    std::vector<float> water(cells, 0.0f);
    std::vector<float> sediment(cells, 0.0f);
    std::vector<float> surf(cells, 0.0f);
    std::vector<float> water_next(cells, 0.0f);
    std::vector<float> sed_next(cells, 0.0f);
    std::vector<float> dh(cells, 0.0f);

    const auto idx = [m](int x, int z) -> std::size_t {
        return static_cast<std::size_t>(z) * static_cast<std::size_t>(m) +
               static_cast<std::size_t>(x);
    };
    const int dx[4] = {-1, 1, 0, 0};
    const int dz[4] = {0, 0, -1, 1};

    std::size_t visits = 0;
    for (int it = 0; it < p.iterations; ++it) {
        std::fill(dh.begin(), dh.end(), 0.0f);
        for (int z = 1; z < m - 1; ++z) {
            for (int x = 1; x < m - 1; ++x) {
                ++visits;
                const std::size_t c = idx(x, z);
                for (int k = 0; k < 4; ++k) {
                    const std::size_t nb = idx(x + dx[k], z + dz[k]);
                    const float d = h[c] - h[nb];
                    if (d > p.talus_height) {
                        const float move = p.thermal_rate * (d - p.talus_height) * 0.25f;
                        dh[c] -= move;
                        dh[nb] += move;
                    }
                }
            }
        }
        for (std::size_t i = 0; i < cells; ++i) {
            h[i] += dh[i];
        }

        for (std::size_t i = 0; i < cells; ++i) {
            water[i] += p.rain_per_sweep;
            surf[i] = h[i] + water[i];
        }
        std::fill(water_next.begin(), water_next.end(), 0.0f);
        std::fill(sed_next.begin(), sed_next.end(), 0.0f);
        std::fill(dh.begin(), dh.end(), 0.0f);
        for (int z = 1; z < m - 1; ++z) {
            for (int x = 1; x < m - 1; ++x) {
                ++visits;
                const std::size_t c = idx(x, z);
                const float w = water[c];
                int best = -1;
                float best_surf = surf[c];
                for (int k = 0; k < 4; ++k) {
                    const std::size_t nb = idx(x + dx[k], z + dz[k]);
                    if (surf[nb] < best_surf) {
                        best_surf = surf[nb];
                        best = k;
                    }
                }
                if (best < 0 || w <= 0.0f) {
                    dh[c] += sediment[c];
                    water_next[c] += w;
                    continue;
                }
                const std::size_t nb = idx(x + dx[best], z + dz[best]);
                const float diff = surf[c] - surf[nb];
                const float flow = (diff * 0.5f < w) ? (diff * 0.5f) : w;
                const float capacity = p.sediment_capacity * diff * flow;
                float carried = sediment[c];
                if (carried < capacity) {
                    const float erode = p.solubility * (capacity - carried);
                    dh[c] -= erode;
                    carried += erode;
                } else {
                    const float drop = p.deposition * (carried - capacity);
                    dh[c] += drop;
                    carried -= drop;
                }
                const float frac = flow / w;
                water_next[nb] += flow;
                water_next[c] += (w - flow);
                sed_next[nb] += carried * frac;
                sed_next[c] += carried * (1.0f - frac);
            }
        }
        for (std::size_t i = 0; i < cells; ++i) {
            h[i] += dh[i];
            water[i] = water_next[i] * (1.0f - p.evaporation);
            sediment[i] = sed_next[i];
        }
    }

    out_offset.assign(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), 0.0f);
    for (int z = 0; z < n; ++z) {
        for (int x = 0; x < n; ++x) {
            const std::size_t src = idx(x + halo, z + halo);
            float off = h[src] - heights[src];
            if (off > p.max_offset)
                off = p.max_offset;
            if (off < -p.max_offset)
                off = -p.max_offset;
            out_offset[static_cast<std::size_t>(z) * static_cast<std::size_t>(n) +
                       static_cast<std::size_t>(x)] = off;
        }
    }
    return visits;
}

std::size_t ExpectedCroppedVisits(int n, int halo, int iterations) {
    const int m = n + 2 * halo;
    std::size_t visits = 0;
    for (int it = 0; it < iterations; ++it) {
        const int remaining = iterations - it - 1;
        const int inset = std::max(0, halo - 3 * remaining);
        const int thermal = std::max(1, inset - 3);
        const int hydraulic = std::max(1, inset - 1);
        const auto thermal_side = static_cast<std::size_t>(m - 2 * thermal);
        const auto hydraulic_side = static_cast<std::size_t>(m - 2 * hydraulic);
        visits += thermal_side * thermal_side + hydraulic_side * hydraulic_side;
    }
    return visits;
}

std::vector<float> BuildIrregularHeights(int n, int halo) {
    auto heights = BuildHeights(n, halo);
    // Irregular slopes and pits right through the crop boundary.
    std::uint32_t state = 1337;
    for (auto& height : heights) {
        state = state * 1664525u + 1013904223u;
        height += static_cast<float>(state >> 24) * 0.125f;
    }
    return heights;
}

TEST(HydraulicErosion, CroppedSweepsSaveWorkAndMatchFullSweepReferenceBitForBit) {
    struct PresetExpectation {
        int iterations;
        std::size_t cropped_visits;
        std::size_t full_visits;
    };
    // Pinned visit counts for shipping 64-cell regions with +8 halo padding.
    constexpr std::array<PresetExpectation, 5> kCases{{
        {1, 9256u, 12800u},
        {4, 47476u, 59168u},
        {9, 138488u, 165888u},
        {10, 160412u, 192080u},
        {24, 631048u, 762048u},
    }};
    constexpr int n = 64;
    constexpr int extra = 8;
    for (const auto& tc : kCases) {
        HydroErosionParams params;
        params.iterations = tc.iterations;
        const int halo = tc.iterations + extra;
        const auto heights = BuildIrregularHeights(n, halo);

        std::vector<float> cropped, reference, wider;
        const auto visits = BakeHydraulicErosion(heights, n, halo, params, cropped);
        const auto full_visits =
            ReferenceFullSweepBakeHydraulicErosion(heights, n, halo, params, reference);
        const auto expected_visits = ExpectedCroppedVisits(n, halo, tc.iterations);
        EXPECT_EQ(visits, expected_visits) << tc.iterations << " sweeps";
        EXPECT_EQ(full_visits, tc.full_visits) << tc.iterations << " sweeps";
        EXPECT_EQ(visits, tc.cropped_visits) << tc.iterations << " sweeps";
        EXPECT_LT(visits, full_visits) << tc.iterations << " sweeps";

        constexpr int wide = n + 2 * extra;
        const auto wider_visits = BakeHydraulicErosion(heights, wide, tc.iterations, params, wider);
        EXPECT_EQ(wider_visits, ExpectedCroppedVisits(wide, tc.iterations, tc.iterations));
        EXPECT_LE(wider_visits, full_visits);

        ASSERT_EQ(cropped.size(), static_cast<std::size_t>(n) * static_cast<std::size_t>(n));
        ASSERT_EQ(reference.size(), cropped.size());
        ASSERT_EQ(wider.size(), static_cast<std::size_t>(wide) * static_cast<std::size_t>(wide));
        for (std::size_t z = 0; z < static_cast<std::size_t>(n); ++z) {
            for (std::size_t x = 0; x < static_cast<std::size_t>(n); ++x) {
                const auto actual_bits = std::bit_cast<std::uint32_t>(cropped[z * n + x]);
                const auto ref_bits = std::bit_cast<std::uint32_t>(reference[z * n + x]);
                const auto wide_bits =
                    std::bit_cast<std::uint32_t>(wider[(z + extra) * wide + x + extra]);
                ASSERT_EQ(actual_bits, ref_bits)
                    << tc.iterations << " sweeps vs full-sweep reference at " << x << ", " << z;
                ASSERT_EQ(actual_bits, wide_bits)
                    << tc.iterations << " sweeps vs wider crop at " << x << ", " << z;
            }
        }
    }

    // Minimum legal halo (halo == iterations) must also match the full-sweep reference bit-for-bit.
    for (const int iterations : {1, 4, 9, 10, 24}) {
        HydroErosionParams params;
        params.iterations = iterations;
        constexpr int small_n = 16;
        const auto heights = BuildIrregularHeights(small_n, iterations);
        std::vector<float> cropped, reference;
        const auto visits = BakeHydraulicErosion(heights, small_n, iterations, params, cropped);
        const auto full_visits =
            ReferenceFullSweepBakeHydraulicErosion(heights, small_n, iterations, params, reference);
        EXPECT_EQ(visits, ExpectedCroppedVisits(small_n, iterations, iterations));
        if (iterations >= 3) {
            EXPECT_LT(visits, full_visits);
        }
        ASSERT_EQ(cropped.size(), reference.size());
        for (std::size_t i = 0; i < cropped.size(); ++i) {
            ASSERT_EQ(std::bit_cast<std::uint32_t>(cropped[i]),
                      std::bit_cast<std::uint32_t>(reference[i]))
                << "min-halo " << iterations << " sweeps at index " << i;
        }
    }
}

TEST(HydraulicErosion, InteriorIsHaloIndependent) {
    HydroErosionParams params;
    const int n = 32;
    const int halo1 = params.iterations + 8;
    const int halo2 = params.iterations + 16;
    std::vector<float> o1, o2;
    BakeHydraulicErosion(BuildHeights(n, halo1), n, halo1, params, o1);
    BakeHydraulicErosion(BuildHeights(n, halo2), n, halo2, params, o2);
    ASSERT_EQ(o1.size(), o2.size());
    // Byte-identical interior across the two halos (the acceptance criterion).
    EXPECT_EQ(o1, o2)
        << "interior offset depends on halo width (erosion influence exceeds the halo)";
}

TEST(HydraulicErosion, ProducesBoundedNonTrivialRelief) {
    HydroErosionParams params;
    const int n = 32;
    const int halo = params.iterations + 8;
    std::vector<float> offset;
    BakeHydraulicErosion(BuildHeights(n, halo), n, halo, params, offset);

    bool any_negative = false; // peak should erode DOWN somewhere
    bool any_positive = false; // talus/pits should gain material somewhere
    float max_abs = 0.0f;
    for (float v : offset) {
        if (v < -1.0e-3f)
            any_negative = true;
        if (v > 1.0e-3f)
            any_positive = true;
        const float a = (v < 0.0f) ? -v : v;
        if (a > max_abs)
            max_abs = a;
    }
    EXPECT_TRUE(any_negative) << "erosion never lowered the steep peak";
    EXPECT_TRUE(any_positive) << "erosion never deposited material";
    EXPECT_LE(max_abs, params.max_offset + 1.0e-3f) << "offset exceeded the clamp";
}

} // namespace
