// deterministic thermal+hydraulic erosion kernel tests.
//
// Pins the three load-bearing properties before this feeds a world_hash bump:
//   1. DETERMINISM: same input + params -> bit-identical offset.
//   2. The reference slope has identical offsets for both tested halo widths.
//      On irregular ground, compare crops of the same padded grid so the
//      two runs see exactly the same boundary conditions.
//   3. The kernel produces non-trivial, bounded relief on steep terrain.

#include "gtest/gtest.h"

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

TEST(HydraulicErosion, CroppedSweepsSaveWorkAndMatchTheWiderBakeBitForBit) {
    // Use the very same padded input in both calls. Asking for more output around the
    // region forces the second bake to retain the neighbours skipped by the first.
    for (const int iterations : {1, 4, 9, 10, 24}) {
        HydroErosionParams params;
        params.iterations = iterations;
        constexpr int n = 64;
        constexpr int extra = 8;
        const int halo = iterations + extra;
        const int side = n + 2 * halo;
        auto heights = BuildHeights(n, halo);
        // Irregular slopes and pits right through the crop boundary.
        std::uint32_t state = 1337;
        for (auto& height : heights) {
            state = state * 1664525u + 1013904223u;
            height += static_cast<float>(state >> 24) * 0.125f;
        }
        std::vector<float> cropped, wider;
        const auto visits = BakeHydraulicErosion(heights, n, halo, params, cropped);
        constexpr int wide = n + 2 * extra;
        const auto more = BakeHydraulicErosion(heights, wide, iterations, params, wider);
        EXPECT_LT(visits, more);
        EXPECT_LE(more, static_cast<std::size_t>(2 * iterations * (side - 2) * (side - 2)));
        ASSERT_EQ(cropped.size(), n * n);
        ASSERT_EQ(wider.size(), wide * wide);
        for (std::size_t z = 0; z < n; ++z) {
            for (std::size_t x = 0; x < n; ++x) {
                ASSERT_EQ(std::bit_cast<std::uint32_t>(cropped[z * n + x]),
                          std::bit_cast<std::uint32_t>(wider[(z + extra) * wide + x + extra]))
                    << iterations << " sweeps at " << x << ", " << z;
            }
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
