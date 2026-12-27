#pragma once

// Regional creatures use the same canonical, persistent-ID-ordered component
// inventory and reference encoding as save/load. Retain the v2 projection for
// legacy rosters and the empty-string identity for worlds without creatures.
#include "CreaturePersistence.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include <entt/entt.hpp>

#include "components/AlarmComponents.h"
#include "components/CircadianComponents.h" //  v2: circadian activity
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"
#include "components/PackHunterComponents.h"
#include "components/ThirstComponents.h"           //  v2: thirst state
#include "persistence/WorldPersistenceRoundtrip.h" // Persistence::StableChecksum

namespace luminumbra::ai {

// Computes the id-ordered ecology sub-hash over every CreatureComponent-bearing
// entity in `registry`. Returns the EMPTY string when the roster carries no
// creatures (additivity-neutral; mirrors ComputeScentSubHash).
inline std::string ComputeEcologySubHash(const entt::registry& registry) {
    namespace Comp = ::Luminumbra::Components;

    if (!registry.view<const Comp::CreatureRegionComponent>().empty()) {
        return ::Luminumbra::Persistence::StableChecksum(
            "ecology:v3:" + SerializeCreatureSnapshot(BuildCreatureSnapshot(
                                registry, CreatureSnapshotOptions{.bodies = true})));
    }

    // id-sorted creature set -> stable order independent of view iteration order
    // (exactly the gtest Snapshot's sort key: entt::to_integral ascending).
    auto view = registry.view<const Comp::CreatureComponent>();
    std::vector<entt::entity> es(view.begin(), view.end());
    if (es.empty()) {
        return {}; // additivity-neutral: empty roster == empty sub-hash
    }
    std::sort(es.begin(), es.end(), [](entt::entity a, entt::entity b) {
        return entt::to_integral(a) < entt::to_integral(b);
    });

    // Canonical text in the same field set + order as the gtest Snapshot. Full
    // float precision (17 sig digits) so no projected bit is lost before the
    // StableChecksum folds it. Per-component presence is encoded so a creature
    // with a genome and one without are unambiguously distinguished.
    // sub-hash v2 — energy, species_id, the heritable
    // SENSORY genes, thirst, and circadian activity join the projection.
    // Divergence in any of these was previously invisible to the oracle until it
    // flipped an action; now it localizes under `ecology` directly. The version
    // literal flips v1 -> v2 (one deliberate populated-golden transition); the
    // empty roster still returns "" (additivity-neutral, canonical untouched).
    std::ostringstream bytes;
    bytes << "ecology:v2:" << es.size() << ':' << std::setprecision(17);
    for (auto e : es) {
        const auto& tf = registry.get<Comp::TransformComponent>(e);
        const auto& cr = registry.get<Comp::CreatureComponent>(e);
        bytes << tf.position.x << ',' << tf.position.y << ',' << tf.position.z << ',' << cr.wish_x
              << ',' << cr.wish_z << ',' << cr.hunger << ',' << cr.stamina << ','
              << static_cast<int>(cr.eaten) << ',' << cr.energy << ',' << cr.species_id;
        if (const auto* gn = registry.try_get<Comp::CreatureGenomeComponent>(e)) {
            bytes << ",g:" << gn->move_speed << ',' << gn->generation << ',' << gn->age_ticks << ','
                  << gn->vision_range << ',' << gn->hearing_range << ',' << gn->vision_cos_half_fov;
        }
        if (const auto* al = registry.try_get<Comp::AlarmComponent>(e)) {
            bytes << ",a:" << al->level;
        }
        if (const auto* pk = registry.try_get<Comp::PackHunterComponent>(e)) {
            bytes << ",p:" << pk->coord_x << ',' << pk->coord_z << ','
                  << static_cast<int>(pk->in_pack);
        }
        if (const auto* th = registry.try_get<Comp::ThirstComponent>(e)) {
            bytes << ",t:" << th->thirst << ',' << static_cast<int>(th->drinking);
        }
        if (const auto* cc = registry.try_get<Comp::CircadianComponent>(e)) {
            bytes << ",c:" << cc->activity << ',' << static_cast<int>(cc->nocturnal);
        }
        // Only a flyer has this component, so a roster of walkers hashes exactly as before.
        if (const auto* fl = registry.try_get<Comp::CreatureFlightComponent>(e)) {
            bytes << ",f:" << static_cast<int>(fl->mode) << ',' << fl->agl << ',' << fl->heading_x
                  << ',' << fl->heading_z << ',' << fl->energy << ',' << fl->mode_ticks << ','
                  << fl->anchor_x << ',' << fl->anchor_z << ',' << static_cast<int>(fl->circle_dir)
                  << ',' << static_cast<int>(fl->site_valid);
        }
        // Only an animal that was hit has this one.
        if (const auto* wound = registry.try_get<Comp::CreatureWoundComponent>(e)) {
            bytes << ",w:" << wound->health << ',' << wound->from_x << ',' << wound->from_z << ','
                  << wound->hit_tick;
        }
        // Only a hunter that deals with a player has this.
        if (const auto* threat = registry.try_get<Comp::CreatureThreatComponent>(e)) {
            bytes << ",h:" << static_cast<int>(threat->stage) << ',' << threat->since << ','
                  << threat->until << ',' << threat->seen_tick << ',' << threat->target << ','
                  << threat->target_generation << ',' << threat->aim_x_mm << ',' << threat->aim_z_mm
                  << ',' << threat->chase_tick << ',' << threat->start_x_mm << ','
                  << threat->start_z_mm << ',' << threat->mark_tick << ',' << threat->mark_x_mm
                  << ',' << threat->mark_z_mm << ',' << threat->strike_tick;
        }
        bytes << ';';
    }
    return ::Luminumbra::Persistence::StableChecksum(bytes.str());
}

} // namespace luminumbra::ai
