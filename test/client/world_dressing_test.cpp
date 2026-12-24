// CPU-only determinism coverage for the ambient-wildlife placement
// (src/luminumbra_client/WorldDressing.cpp): a pure, order-stable function of
// (params, callbacks), so it can run on a background job. No GL, no world system,
// no entt. Trees, rocks and bushes are covered by world_scatter_test.cpp.

#include "WorldDressing.h"
#include "luminumbra_common/core/IntegerPrimitives.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>

namespace {

using Luminumbra::Client::ComputeWorldDressing;
using Luminumbra::Client::CreaturePlacement;
using Luminumbra::Client::WorldDressingCallbacks;
using Luminumbra::Client::WorldDressingParams;
using Luminumbra::Client::WorldDressingResult;

// FNV-1a over the bytes of each FIELD in declaration order (never over whole
// structs — padding bytes are indeterminate and would make the hash lie).
struct FnvHasher {
    std::uint64_t h = Luminumbra::Core::kFnv1a64StandardBasis;
    void bytes(const void* p, std::size_t n) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    }
    template<typename T>
    void field(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>, "hash fields must be POD");
        bytes(&v, sizeof(v));
    }
    void vec3(const glm::vec3& v) {
        field(v.x);
        field(v.y);
        field(v.z);
    }
};

std::uint64_t HashPlacements(const WorldDressingResult& r) {
    FnvHasher f;
    for (const CreaturePlacement& c : r.wildlife) {
        f.field(c.kind);
        f.vec3(c.position);
        f.field(c.yaw);
        f.field(c.species_index);
        f.field(c.size);
        f.vec3(c.build_scale);
        f.field(c.thirst);
        f.field(c.anim_phase);
        f.field(c.female);
    }
    return f.h;
}

// Synthetic world: gently rolling terrain well above water, one biome. Pure functions of (x, z),
// so re-running the computation exercises only its own RNG/iteration order.
WorldDressingCallbacks SyntheticCallbacks(float terrain_base = 10.0f) {
    WorldDressingCallbacks cbs;
    cbs.terrain_height = [terrain_base](float x, float z) {
        return terrain_base + std::sin(x * 0.05f) * 3.0f + std::cos(z * 0.07f) * 2.0f;
    };
    cbs.water_level = [](float, float) {
        return 0.0f;
    };
    cbs.biome_name = [](float, float) {
        return std::string("meadow");
    };
    cbs.species_for_biome = [](const std::string&, std::size_t pick) {
        return static_cast<int>(pick % 5); // deterministic 5-species roster
    };
    return cbs;
}

WorldDressingParams SyntheticParams() {
    WorldDressingParams p;
    p.anchor_x = 100.0f;
    p.anchor_z = -40.0f;
    p.compute_wildlife = true;
    p.herd_count = 12;
    return p;
}

} // namespace

// This helper only compares local test results; no persisted or cross-process digest uses it.
TEST(WorldDressing, EmptyPlacementHashUsesStandardBasis) {
    const WorldDressingResult empty;
    EXPECT_EQ(HashPlacements(empty), Luminumbra::Core::kFnv1a64StandardBasis);
}

// The wildlife loop: deterministic across runs, creature entries carry resolved
// roster indices, and on a fully flooded terrain the loop emits ONLY the capped
// drinking-spot water holes (max 3) and zero creatures — the legacy water-cell
// `continue` behavior.
TEST(WorldDressing, WildlifeDeterministicAndWaterHolesCapped) {
    const WorldDressingParams params = SyntheticParams();

    {
        const WorldDressingCallbacks cbs = SyntheticCallbacks();
        const WorldDressingResult a = ComputeWorldDressing(params, cbs);
        const WorldDressingResult b = ComputeWorldDressing(params, cbs);
        std::size_t creatures = 0;
        for (const CreaturePlacement& c : a.wildlife) {
            if (c.kind != CreaturePlacement::Kind::Creature)
                continue;
            ++creatures;
            EXPECT_GE(c.species_index, 0);
            EXPECT_LT(c.species_index, 5);
        }
        EXPECT_GT(creatures, 0u);
        EXPECT_LE(a.wildlife.size(), static_cast<std::size_t>(params.herd_count));
        ASSERT_EQ(a.wildlife.size(), b.wildlife.size());
        EXPECT_EQ(HashPlacements(a), HashPlacements(b));
        EXPECT_NE(HashPlacements(a), HashPlacements({}));
    }

    {
        // Sink the terrain below the water line: every candidate is a water
        // cell -> at most 3 water holes, no creatures.
        WorldDressingCallbacks flooded = SyntheticCallbacks(-20.0f);
        const WorldDressingResult r = ComputeWorldDressing(params, flooded);
        std::size_t holes = 0, creatures = 0;
        for (const CreaturePlacement& c : r.wildlife) {
            if (c.kind == CreaturePlacement::Kind::WaterHole)
                ++holes;
            else
                ++creatures;
        }
        EXPECT_EQ(creatures, 0u);
        EXPECT_LE(holes, 3u);
        EXPECT_GT(holes, 0u);
    }
}
