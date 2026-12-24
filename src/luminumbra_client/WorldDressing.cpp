#include "WorldDressing.h"

#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/systems/CreatureProcgen.h" // genome -> body-proportion build

#include <cmath>

namespace Luminumbra::Client {

std::vector<CreaturePlacement> ComputeWildlifePlacements(const WorldDressingParams& params,
                                                         const WorldDressingCallbacks& cbs) {
    std::vector<CreaturePlacement> out;
    // LIVING WORLD ambient-wildlife candidate loop (moved verbatim). Its own
    // DeterministicRng stream — separate from the scatter. A
    // water-cell candidate `continue`s after only the ang/rad draws, exactly as
    // the legacy loop did, so the stream position of every later creature is
    // preserved. The EnTT emplaces / physics avatars / skinned-rig pointers are
    // NOT computed here — the consume side owns those (main-thread-only).
    auto wgen = luminumbra::core::DeterministicRng::seeded(0xFA0FA0u, 4242u, 1u);
    int wlHoles = 0;
    for (int i = 0; i < params.herd_count; ++i) {
        const float ang = wgen.next_unit() * 6.2831853f;
        const float rad = 10.0f + wgen.next_unit() * 60.0f;
        const float wx = params.anchor_x + std::cos(ang) * rad;
        const float wz = params.anchor_z + std::sin(ang) * rad;
        const float gy = cbs.terrain_height(wx, wz);
        if (gy <= cbs.water_level(wx, wz) + 0.3f) {
            // Water cell: drop a few DRINKING SPOTS at the water so the
            // wired thirst system has somewhere to steer creatures. Capped.
            if (wlHoles < 3) {
                CreaturePlacement hole;
                hole.kind = CreaturePlacement::Kind::WaterHole;
                hole.position = glm::vec3(wx, cbs.water_level(wx, wz), wz);
                out.push_back(hole);
                ++wlHoles;
            }
            continue; // not in water
        }
        // Biome-appropriate species: pick among the species that inhabit the
        // local biome (generalists included); the injected resolver applies the
        // fall-back-to-full-roster rule. No RNG draws in selection (pure pick).
        const int species_index =
            cbs.species_for_biome(cbs.biome_name(wx, wz), static_cast<std::size_t>(i));
        const float size = 0.8f + wgen.next_unit() * 0.7f; // overall size multiplier
        // Procedural BUILD: non-uniform body proportions from sampled build
        // genes give each creature a distinct silhouette (tall/stocky/long)
        // from the same mesh (CreatureProcgen).
        luminumbra::creature::CreatureBuildGenome bg;
        bg.height = wgen.next_unit();
        bg.girth = wgen.next_unit();
        bg.length = wgen.next_unit();
        bg.size = size;
        const luminumbra::creature::CreatureBuild build =
            luminumbra::creature::ComputeCreatureBuild(bg);
        CreaturePlacement c;
        c.kind = CreaturePlacement::Kind::Creature;
        c.position = glm::vec3(wx, gy + 1.2f, wz); // settle onto ground
        c.yaw = ang;
        c.species_index = species_index;
        c.size = size;
        c.build_scale = glm::vec3(build.scale_x, build.scale_y, build.scale_z);
        c.female = (i % 2 == 0);
        // Survival: every creature thirsts (seeks the drinking spots above).
        c.thirst = 0.1f + wgen.next_unit() * 0.25f;
        c.anim_phase = wgen.next_unit(); // staggered clip phase (consume: * 2.0)
        out.push_back(c);
    }
    return out;
}

WorldDressingResult ComputeWorldDressing(const WorldDressingParams& params,
                                         const WorldDressingCallbacks& cbs) {
    WorldDressingResult result;
    if (params.compute_wildlife) {
        result.wildlife = ComputeWildlifePlacements(params, cbs);
    }
    return result;
}

} // namespace Luminumbra::Client
