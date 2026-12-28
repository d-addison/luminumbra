// Emitters bound to selected world anchors (landmarks, caves, animals, biomes).
#include "ParticlePass.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace Luminumbra::Rendering {

namespace {

ParticlePass::Curve Tinted(ParticlePass::Curve curve, float tint) {
    for (float& point : curve.points) {
        point *= tint;
    }
    return curve;
}

} // namespace

std::size_t ParticlePass::acquire_anchor_emitter(const std::filesystem::path& root,
                                                 const EffectAnchor& anchor) {
    const auto file = m_anchor_files.find(anchor.emitter);
    if (file != m_anchor_files.end()) {
        if (!file->second.loaded) {
            return kMaxEmitters;
        }
        const auto idle = std::ranges::find_if(m_active_emitters, [](const ActiveEmitter& e) {
            return e.anchor_pool && !e.anchor_bound;
        });
        if (idle != m_active_emitters.end()) {
            idle->data = file->second;
            return static_cast<std::size_t>(idle - m_active_emitters.begin());
        }
    } else if (m_anchor_files.size() == kMaxAnchorFiles) {
        return kMaxEmitters;
    }
    const auto pool = std::ranges::count_if(m_active_emitters, &ActiveEmitter::anchor_pool);
    if (static_cast<std::size_t>(pool) >= kAnchorPool || m_active_emitters.size() >= kMaxEmitters) {
        return kMaxEmitters;
    }
    const std::uint32_t id = add_emitter(root / anchor.emitter, anchor.position);
    if (id == kInvalidEmitter) {
        m_anchor_files.try_emplace(anchor.emitter); // reported once, not every frame
        return kMaxEmitters;
    }
    ActiveEmitter& added = m_active_emitters.back();
    added.anchor_pool = true;
    m_anchor_files.insert_or_assign(anchor.emitter, added.data);
    return m_active_emitters.size() - 1;
}

void ParticlePass::bind_effect_anchors(const std::filesystem::path& particle_data_root,
                                       std::span<const EffectAnchor> ranked) {
    m_anchor_stats = {};
    const auto sprays = static_cast<std::size_t>(
        std::ranges::count_if(m_active_emitters, [](const ActiveEmitter& e) {
            return e.waterfall_spray && e.spawn_scale > 0.0f;
        }));
    const std::size_t room = kMaxPlaceEmitters - std::min(sprays, kMaxPlaceEmitters);
    const auto kept = ranked.first(std::min(ranked.size(), room));
    m_anchor_stats.refused_budget = ranked.size() - kept.size();

    // Retire first, so a new anchor can take the emitter this frame. Their particles go in one
    // sweep, not one per emitter.
    std::array<bool, kMaxEmitters> retire{};
    bool purge = false;
    for (std::size_t i = 0; i < m_active_emitters.size(); ++i) {
        ActiveEmitter& emitter = m_active_emitters[i];
        if (!emitter.anchor_bound || std::ranges::any_of(kept, [&](const EffectAnchor& anchor) {
                return anchor.same_place(emitter.anchor) &&
                       anchor.emitter == emitter.anchor.emitter;
            })) {
            continue;
        }
        emitter.anchor_bound = false;
        emitter.spawn_scale = 0.0f;
        retire[i] = true;
        purge = true;
        ++m_anchor_stats.retired;
    }
    if (purge) {
        retire_emitters_particles(retire);
    }

    for (const EffectAnchor& anchor : kept) {
        const auto bound = std::ranges::find_if(m_active_emitters, [&](const ActiveEmitter& e) {
            return e.anchor_bound && e.anchor.same_place(anchor);
        });
        auto index = static_cast<std::size_t>(bound - m_active_emitters.begin());
        const bool fresh = bound == m_active_emitters.end();
        if (fresh) {
            index = acquire_anchor_emitter(particle_data_root, anchor);
            if (index == kMaxEmitters) {
                ++m_anchor_stats.refused_file;
                continue;
            }
        }
        ActiveEmitter& emitter = m_active_emitters[index];
        if (fresh) {
            // The stream belongs to the place, not to the emitter it happens to get.
            emitter.category = ParticleCategory::Ambient;
            emitter.ambient_scope = anchor.source == EffectSource::Biome
                                        ? static_cast<AmbientScope>(anchor.parent % kEveryBiome)
                                        : kEveryBiome;
            emitter.rng_seed = derive_emitter_seed(
                m_world_seed,
                anchor.parent,
                (static_cast<std::uint32_t>(anchor.source) << 24u) ^ anchor.index);
            emitter.rng_state = emitter.rng_seed != 0 ? emitter.rng_seed : 1u;
            emitter.spawn_accumulator = 0.0;
        }
        if (fresh || emitter.anchor.tint != anchor.tint) {
            const EmitterData& authored = m_anchor_files.at(anchor.emitter);
            emitter.data.r_curve = Tinted(authored.r_curve, anchor.tint.r);
            emitter.data.g_curve = Tinted(authored.g_curve, anchor.tint.g);
            emitter.data.b_curve = Tinted(authored.b_curve, anchor.tint.b);
        }
        emitter.anchor = anchor;
        emitter.anchor_bound = true;
        set_emitter_origin(emitter.id, anchor.position);
        set_emitter_spawn_scale(emitter.id, std::clamp(anchor.strength, 0.0f, 1.0f));
        ++m_anchor_stats.bound;
    }

    if (!m_anchor_refusal_reported &&
        m_anchor_stats.refused_budget + m_anchor_stats.refused_file > 0) {
        m_anchor_refusal_reported = true;
        spdlog::warn("Effect anchors refused: {} over the {} place emitters, {} without a usable "
                     "emitter file",
                     m_anchor_stats.refused_budget,
                     kMaxPlaceEmitters,
                     m_anchor_stats.refused_file);
    }
}

} // namespace Luminumbra::Rendering
