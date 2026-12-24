#include "ParticlePass.h"
#include "../rhi/DrawResources.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/IntegerPrimitives.h"

#include "../PassShaderLayouts.h" // enumerable ExpectedLayout registry
#include "../rhi/DebugGroups.h"
#include "core/Log.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>

namespace Luminumbra::Rendering {

namespace {

uint8_t to_unorm8(float v) {
    return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

// splitmix64 -- a strong, fast, deterministic mixer for seed derivation.
uint64_t splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Render-only xorshift64 (particle spawn jitter). Reproducible per emitter seed
// but NEVER feeds world_hash.
uint64_t xorshift64(uint64_t& state) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

float rng_unit(uint64_t& state) {
    // 24 high bits -> [0,1).
    return static_cast<float>(xorshift64(state) >> 40) / 16777216.0f;
}

float rng_signed(uint64_t& state) {
    return rng_unit(state) * 2.0f - 1.0f;
}

void parse_curve(const nlohmann::json& node, ParticlePass::Curve& out) {
    if (!node.is_array()) {
        return;
    }
    const std::size_t n = std::min<std::size_t>(node.size(), ParticlePass::kCurvePoints);
    for (std::size_t i = 0; i < n; ++i) {
        out.points[i] = node[i].get<float>();
    }
    // If fewer than kCurvePoints were given, hold the last value.
    for (std::size_t i = n; i < ParticlePass::kCurvePoints && n > 0; ++i) {
        out.points[i] = out.points[n - 1];
    }
}

} // namespace

float ParticlePass::Curve::sample(float t) const {
    t = std::clamp(t, 0.0f, 1.0f);
    const float scaled = t * static_cast<float>(kCurvePoints - 1);
    const std::size_t i0 = static_cast<std::size_t>(scaled);
    const std::size_t i1 = std::min(i0 + 1, kCurvePoints - 1);
    const float frac = scaled - static_cast<float>(i0);
    return glm::mix(points[i0], points[i1], frac);
}

// Three fixed levels cover exactly kMaxInstances slots, with no empty-word scan.
// Storage is bounded to 1024 slot words, 16 summaries and one root word.
struct ParticlePass::ActiveSlots {
    static constexpr std::size_t kWordBits = 64;
    static constexpr std::size_t kSlotWords = kMaxInstances / kWordBits;
    static constexpr std::size_t kGroups = kSlotWords / kWordBits;
    static_assert(kMaxInstances == kWordBits * kWordBits * kGroups && kGroups <= kWordBits);
    std::array<uint64_t, kSlotWords> slots{};
    std::array<uint64_t, kGroups> groups{};
    uint64_t root = 0;
    // Render-thread scratch: at most one impact for each of kMaxInstances slots.
    struct Impact {
        glm::vec3 pos;
        ParticleCategory source;
    };
    std::vector<Impact> impacts;

    void insert(std::size_t slot) {
        const auto word = slot / kWordBits;
        const auto group = word / kWordBits;
        slots[word] |= uint64_t{1} << (slot % kWordBits);
        groups[group] |= uint64_t{1} << (word % kWordBits);
        root |= uint64_t{1} << group;
    }

    void erase(std::size_t slot) {
        const auto word = slot / kWordBits;
        const auto group = word / kWordBits;
        slots[word] &= ~(uint64_t{1} << (slot % kWordBits));
        if (slots[word] == 0) {
            groups[group] &= ~(uint64_t{1} << (word % kWordBits));
            if (groups[group] == 0) {
                root &= ~(uint64_t{1} << group);
            }
        }
    }

    // Returns the first free slot at or after start, or the capacity sentinel.
    std::size_t next_free(std::size_t start) const {
        auto mask = ~uint64_t{0} << (start % kWordBits);
        for (auto word = start / kWordBits; word < kSlotWords; ++word) {
            const auto free = ~slots[word] & mask;
            if (free != 0) {
                return word * kWordBits + static_cast<std::size_t>(std::countr_zero(free));
            }
            mask = ~uint64_t{0};
        }
        return kMaxInstances;
    }

    // Returns the first active slot at or after start, or the capacity sentinel.
    // At most five word lookups skip arbitrarily long gaps in constant time.
    std::size_t next(std::size_t start) const {
        if (start >= kMaxInstances) {
            return kMaxInstances;
        }
        auto word = start / kWordBits;
        const auto remaining_slots = slots[word] & (~uint64_t{0} << (start % kWordBits));
        if (remaining_slots != 0) {
            return word * kWordBits + static_cast<std::size_t>(std::countr_zero(remaining_slots));
        }
        ++word;
        if (word >= kSlotWords) {
            return kMaxInstances;
        }
        auto group = word / kWordBits;
        auto remaining_words = groups[group] & (~uint64_t{0} << (word % kWordBits));
        if (remaining_words == 0) {
            const auto remaining_groups = root & (~uint64_t{0} << (group + 1));
            if (remaining_groups == 0) {
                return kMaxInstances;
            }
            group = static_cast<std::size_t>(std::countr_zero(remaining_groups));
            remaining_words = groups[group];
        }
        word = group * kWordBits + static_cast<std::size_t>(std::countr_zero(remaining_words));
        return word * kWordBits + static_cast<std::size_t>(std::countr_zero(slots[word]));
    }
};

ParticlePass::ParticlePass() = default;
ParticlePass::~ParticlePass() = default;

std::size_t ParticlePass::live_precipitation_particle_count() const {
    if (m_live_count == 0) {
        return 0;
    }
    std::array<std::size_t, 3> indices{kMaxEmitters, kMaxEmitters, m_splash_emitter_index};
    // Ownership lookup is bounded by kMaxEmitters and the two precipitation ids.
    for (std::size_t index = 0; index < m_active_emitters.size(); ++index) {
        for (std::size_t kind = 0; kind < m_precip_emitters.size(); ++kind) {
            if (m_precip_emitters[kind] != kInvalidEmitter &&
                m_active_emitters[index].id == m_precip_emitters[kind]) {
                indices[kind] = index;
            }
        }
    }
    std::size_t count = 0;
    // Visit only live slots, bounded by kMaxInstances, without copying particle state.
    for (auto slot = m_active_slots->next(0); slot < kMaxInstances;
         slot = m_active_slots->next(slot + 1)) {
        const auto owner = m_particles[slot].emitter_index;
        if (owner == indices[0] || owner == indices[1] || owner == indices[2]) {
            ++count;
        }
    }
    return count;
}

std::vector<ParticlePass::LiveParticleState> ParticlePass::live_particle_states() const {
    std::vector<LiveParticleState> states;
    states.reserve(m_live_count);
    for (const auto& particle : m_particles) {
        if (particle.alive) {
            states.push_back({.pos = particle.pos,
                              .vel = particle.vel,
                              .age = particle.age,
                              .lifetime = particle.lifetime,
                              .emitter_index = particle.emitter_index});
        }
    }
    return states;
}

void ParticlePass::init_shader(const std::filesystem::path& root_path) {
    // Re-home of magical_particles. Billboard expansion now happens in the
    // vertex stage (4 verts/instance via gl_VertexID); the geometry shader is
    // retired because the Shader class is vert+frag only.
    m_shader = std::make_unique<Shader>(
        (root_path / "res/shaders/magical_particles.vert").string().c_str(),
        (root_path / "res/shaders/magical_particles.frag").string().c_str());
    // Validate soft-particle depth and dust lighting inputs against the registry.
    if (m_shader && m_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("magical_particles");
            layout && !m_shader->ValidateLayout(*layout)) {
            m_shader.reset();
        }
    }
}

void ParticlePass::init_geometry_shader(const std::filesystem::path& root_path) {
    m_geometry_shader =
        Shader::WithGeometry((root_path / "res/shaders/magical_particles.vert").string().c_str(),
                             (root_path / "res/shaders/magical_particles.geom").string().c_str(),
                             (root_path / "res/shaders/magical_particles.frag").string().c_str());
    if (m_geometry_shader && m_geometry_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("magical_particles");
            layout && !m_geometry_shader->ValidateLayout(*layout)) {
            m_geometry_shader.reset();
        }
    }
}

void ParticlePass::init_buffers() {
    m_particles.assign(kMaxInstances, Particle{});
    m_active_slots = std::make_unique<ActiveSlots>();
    m_update_slot_visits = 0;
    m_ring_head = 0;
    m_live_count = 0;
    m_quota = {};
    m_effect_instances.clear();

    m_buffers.init();
    m_frame_instance_count = 0;
}

void ParticlePass::destroy_buffers() {
    m_buffers.reset();
    m_external.clear_adopted();
    m_active_slots.reset();
    m_update_slot_visits = 0;
    m_particles.clear();
    m_particles.shrink_to_fit();
    m_ring_head = 0;
    m_live_count = 0;
    m_ring_cursor = 0;
    m_frame_instance_count = 0;
    m_quota = {};
    m_effect_instances.clear();
}

void ParticlePass::reset_shader() {
    m_shader.reset();
    m_geometry_shader.reset();
}

uint32_t ParticlePass::add_emitter(const std::filesystem::path& json_path,
                                   const glm::vec3& world_origin) {
    if (m_active_emitters.size() >= kMaxEmitters) {
        ++m_quota.refused_emitters;
        LUMINUMBRA_CORE_WARN("ParticlePass: emitter cap ({}) reached, ignoring '{}'.",
                             kMaxEmitters,
                             json_path.string());
        return kInvalidEmitter;
    }
    Filesystem::ContentInput in(json_path);
    if (!in) {
        LUMINUMBRA_CORE_WARN("ParticlePass: emitter file not found '{}'.", json_path.string());
        return kInvalidEmitter;
    }

    EmitterData data;
    try {
        nlohmann::json doc = nlohmann::json::parse(in);
        data.name = doc.value("name", json_path.stem().string());
        data.type = doc.value("type", 0u);
        data.spawn_rate = doc.value("spawn_rate", 0.0f);
        data.lifetime = std::max(0.01f, doc.value("lifetime", 1.0f));
        if (doc.contains("origin") && doc["origin"].is_array() && doc["origin"].size() == 3) {
            data.origin = glm::vec3(doc["origin"][0].get<float>(),
                                    doc["origin"][1].get<float>(),
                                    doc["origin"][2].get<float>());
        }
        if (doc.contains("origin_extent") && doc["origin_extent"].is_array() &&
            doc["origin_extent"].size() == 3) {
            data.origin_extent = glm::vec3(doc["origin_extent"][0].get<float>(),
                                           doc["origin_extent"][1].get<float>(),
                                           doc["origin_extent"][2].get<float>());
        }
        if (doc.contains("base_velocity") && doc["base_velocity"].is_array() &&
            doc["base_velocity"].size() == 3) {
            data.base_velocity = glm::vec3(doc["base_velocity"][0].get<float>(),
                                           doc["base_velocity"][1].get<float>(),
                                           doc["base_velocity"][2].get<float>());
        }
        data.velocity_jitter = doc.value("velocity_jitter", 0.0f);
        if (doc.contains("size_curve"))
            parse_curve(doc["size_curve"], data.size_curve);
        if (doc.contains("color_r_curve"))
            parse_curve(doc["color_r_curve"], data.r_curve);
        if (doc.contains("color_g_curve"))
            parse_curve(doc["color_g_curve"], data.g_curve);
        if (doc.contains("color_b_curve"))
            parse_curve(doc["color_b_curve"], data.b_curve);
        if (doc.contains("color_a_curve"))
            parse_curve(doc["color_a_curve"], data.a_curve);
        data.atlas_layer = static_cast<uint16_t>(doc.value("atlas_layer", 0u));
        const std::string blend = doc.value("blend", std::string("additive"));
        data.blend = (blend == "alpha") ? BlendMode::AlphaBlend : BlendMode::Additive;
        //  ( precipitation): optional wind/streak/splash fields. Absent
        // for legacy magical emitters (defaults keep them unaffected).
        data.wind_response = doc.value("wind_response", 0.0f);
        data.streak_aspect = std::max(1.0f, doc.value("streak_aspect", 1.0f));
        data.impact_splash = doc.value("impact_splash", false);
        data.lit_dust = doc.value("shading", std::string()) == "lit_dust";
        data.impact_plane_y = doc.value("impact_plane_y", 0.0f);
        data.loaded = true;
    } catch (const std::exception& e) {
        LUMINUMBRA_CORE_WARN(
            "ParticlePass: failed to parse emitter '{}': {}", json_path.string(), e.what());
        return kInvalidEmitter;
    }

    ActiveEmitter emitter;
    emitter.data = std::move(data);
    emitter.id = m_next_emitter_id++;
    emitter.world_origin = world_origin + emitter.data.origin;
    emitter.rng_seed = 0; // filled by rebuild_emitter_descriptors
    emitter.rng_state = 1;
    if (m_world_seeded) {
        emitter.rng_state = std::max<uint64_t>(derive_emitter_seed(m_world_seed, 0, emitter.id), 1);
    }
    m_active_emitters.push_back(std::move(emitter));
    LUMINUMBRA_CORE_INFO("ParticlePass: emitter '{}' id={} added (rate={}/s).",
                         m_active_emitters.back().data.name,
                         m_active_emitters.back().id,
                         m_active_emitters.back().data.spawn_rate);
    return m_active_emitters.back().id;
}

void ParticlePass::clear_emitters() {
    m_active_emitters.clear();
    m_descriptors.clear();
    m_next_emitter_id = 0;
    m_ambient_emitter_index = kMaxEmitters;
    m_precip_emitters.fill(kInvalidEmitter);
    m_precip_load_attempted.fill(false);
    m_splash_load_attempted = false;
    m_rain_ground.clear();
    m_splash_emitter_index = kNoSplashEmitter;
    // Kill any live particles so existing byte-stable visual gates render an
    // empty (no-op) particle pass.
    for (auto& p : m_particles) {
        p.alive = false;
        p.has_prev_pos = false;
    }
    if (m_active_slots) {
        *m_active_slots = ActiveSlots{};
    }
    m_ring_head = 0;
    m_live_count = 0;
    m_have_view_basis = false;
    m_quota = {};
    m_refusal_reported.fill(false);
    m_effect_instances.clear();
}

void ParticlePass::set_world_seed(uint64_t world_seed) {
    if (m_world_seeded && m_world_seed == world_seed) {
        return;
    }
    m_world_seeded = true;
    m_world_seed = world_seed;
    m_rain_ground.clear();
    for (auto& emitter : m_active_emitters) {
        emitter.rng_state = std::max<uint64_t>(derive_emitter_seed(world_seed, 0, emitter.id), 1);
    }
}

void ParticlePass::set_effect_instances(std::span<const EffectInstance> instances) {
    m_effect_instances.assign(instances.begin(), instances.end());
}

void ParticlePass::release_slot(std::size_t slot) {
    auto& particle = m_particles[slot];
    particle.alive = false;
    particle.has_prev_pos = false;
    m_active_slots->erase(slot);
    --m_quota.of(particle.category).live;
    if (particle.category == ParticleCategory::Ambient) {
        --m_quota.ambient_live[particle.ambient_scope];
    }
}

std::size_t ParticlePass::claim_slot(ParticleCategory category,
                                     uint32_t remaining,
                                     AmbientScope ambient_scope) {
    auto& usage = m_quota.of(category);
    // Authored content has no reserve to exhaust: at capacity it recycles itself.
    if ((category != ParticleCategory::Authored && usage.live >= particle_category_cap(category)) ||
        (category == ParticleCategory::Ambient && m_quota.biome_full(ambient_scope))) {
        m_quota.refuse(category, remaining, EffectRefusalReason::EffectParticleQuotaExceeded);
        return kMaxInstances;
    }
    const uint32_t authored = m_quota.of(ParticleCategory::Authored).live;
    std::size_t slot = m_ring_head;
    if (category != ParticleCategory::Authored && m_live_count < kMaxInstances) {
        // Reserved content fills holes before it takes anything from others.
        slot = m_active_slots->next_free(m_ring_head);
        if (slot == kMaxInstances) {
            slot = m_active_slots->next_free(0);
        }
    } else if (m_live_count == kMaxInstances && authored == 0u) {
        m_quota.refuse(category, remaining, EffectRefusalReason::FrameParticleCapExceeded);
        return kMaxInstances;
    } else {
        // Only authored particles are recycled while alive. The ring keeps its
        // position between claims, so one update walks each slot at most twice.
        while (m_particles[slot].alive &&
               m_particles[slot].category != ParticleCategory::Authored) {
            slot = (slot + 1) % kMaxInstances;
        }
    }
    Particle& particle = m_particles[slot];
    if (particle.alive) {
        --m_quota.of(particle.category).live;
    } else {
        ++m_live_count;
    }
    particle.alive = true;
    particle.has_prev_pos = false;
    particle.category = category;
    if (category == ParticleCategory::Ambient) {
        particle.ambient_scope = ambient_scope;
        ++m_quota.ambient_live[ambient_scope];
    }
    m_active_slots->insert(slot);
    ++usage.live;
    ++usage.accepted;
    m_ring_head = (slot + 1) % kMaxInstances;
    return slot;
}

void ParticlePass::append_effect_instances(InstanceRecord* records, HistoryRecord* history) {
    const auto requested = static_cast<uint32_t>(m_effect_instances.size());
    const uint32_t ambient = m_quota.of(ParticleCategory::Ambient).live;
    const uint32_t quota = kAmbientParticlesTotal - std::min(ambient, kAmbientParticlesTotal);
    const auto space = static_cast<uint32_t>(kMaxInstances - m_frame_instance_count);
    const uint32_t accepted = std::min({requested, quota, space});
    // The host orders its instances by priority, so overflow drops the tail.
    for (uint32_t i = 0; i < accepted; ++i) {
        records[m_frame_instance_count] = m_effect_instances[i].record;
        history[m_frame_instance_count] = m_effect_instances[i].history;
        ++m_frame_instance_count;
    }
    auto& usage = m_quota.of(ParticleCategory::Effect);
    usage.live = accepted;
    usage.requested = requested;
    usage.accepted = accepted;
    m_quota.refuse(ParticleCategory::Effect,
                   requested - accepted,
                   quota <= space ? EffectRefusalReason::EffectParticleQuotaExceeded
                                  : EffectRefusalReason::FrameParticleCapExceeded);
    m_effect_instances.clear();
}

void ParticlePass::report_new_refusals() {
    for (std::size_t i = 0; i < m_refusal_reported.size(); ++i) {
        const auto& usage = m_quota.usage[i];
        if (usage.refused > 0u && !m_refusal_reported[i]) {
            m_refusal_reported[i] = true;
            LUMINUMBRA_CORE_WARN("ParticlePass: category {} refused {} of {} particles ({}).",
                                 i,
                                 usage.refused,
                                 usage.requested,
                                 effect_refusal_reason_name(usage.reason));
        }
    }
}

void ParticlePass::clear_waterfall_spray() {
    // add_emitter caps the vector at kMaxEmitters; this fixed remap needs no
    // allocation and keeps removal linear in emitters plus the particle ring.
    std::array<uint32_t, kMaxEmitters> remap{};
    uint32_t retained = 0;
    for (std::size_t index = 0; index < m_active_emitters.size(); ++index) {
        remap[index] = m_active_emitters[index].waterfall_spray ? kInvalidEmitter : retained++;
    }
    if (retained == m_active_emitters.size())
        return;
    m_live_count = 0;
    for (std::size_t slot = 0; slot < m_particles.size(); ++slot) {
        auto& particle = m_particles[slot];
        if (!particle.alive)
            continue;
        const auto replacement = remap[particle.emitter_index];
        if (replacement == kInvalidEmitter) {
            release_slot(slot);
        } else {
            particle.emitter_index = replacement;
            ++m_live_count;
        }
    }
    if (m_splash_emitter_index != kNoSplashEmitter)
        m_splash_emitter_index = remap[m_splash_emitter_index];
    if (m_ambient_emitter_index != kMaxEmitters)
        m_ambient_emitter_index = remap[m_ambient_emitter_index];
    std::erase_if(m_active_emitters,
                  [](const ActiveEmitter& emitter) { return emitter.waterfall_spray; });
    m_descriptors.clear();
    // The prepared instance records can still contain the removed spray.
    m_frame_instance_count = 0;
}

void ParticlePass::set_emitter_origin(uint32_t emitter_id, const glm::vec3& base_origin) {
    //  re-anchor a live emitter's spawn region. We apply
    // the SAME convention as add_emitter (world_origin = base + data.origin) so the
    // authored height offset (rain: [0,22,0]) is preserved as the camera moves.
    // Render-only: this never feeds rebuild_emitter_descriptors at a fixed tick, and
    // the descriptor snapshot (world_hash surface) is rebuilt independently from the
    // sim-deterministic schedule -- so moving the render anchor leaves world_hash
    // untouched (one-way rule, regression review).
    for (ActiveEmitter& emitter : m_active_emitters) {
        if (emitter.id == emitter_id) {
            emitter.world_origin = base_origin + emitter.data.origin;
            return;
        }
    }
}

void ParticlePass::set_emitter_spawn_scale(uint32_t emitter_id, float scale) {
    const float clamped = std::isfinite(scale) ? std::max(scale, 0.0f) : 0.0f;
    for (ActiveEmitter& emitter : m_active_emitters) {
        if (emitter.id == emitter_id) {
            emitter.spawn_scale = clamped;
            if (clamped == 0.0f) {
                emitter.spawn_accumulator = 0.0;
            }
            return;
        }
    }
}

float ParticlePass::AmbientMoteFade(float camera_metres) {
    return glm::smoothstep(4.0f, 9.0f, camera_metres);
}

void ParticlePass::update_ambient_motes(const std::filesystem::path& root_path,
                                        const glm::vec3& camera_position) {
    if (m_ambient_emitter_index == kMaxEmitters) {
        if (add_emitter(root_path / "data/common/particles/ambient_motes.json", camera_position) !=
            kInvalidEmitter) {
            m_ambient_emitter_index = m_active_emitters.size() - 1;
            m_active_emitters.back().category = ParticleCategory::Ambient;
        }
    } else {
        auto& emitter = m_active_emitters[m_ambient_emitter_index];
        emitter.world_origin = camera_position + emitter.data.origin;
    }
}

void ParticlePass::set_precipitation(const std::filesystem::path& particle_data_root,
                                     const glm::vec3& camera_position,
                                     float rain_intensity,
                                     float snow_intensity) {
    std::array<float, 2> intensities{rain_intensity, snow_intensity};
    for (float& intensity : intensities) {
        intensity = std::isfinite(intensity) ? std::clamp(intensity, 0.0f, 1.0f) : 0.0f;
    }
    constexpr std::array<const char*, 2> files{"precip_rain.json", "precip_snow.json"};
    for (std::size_t i = 0; i < files.size(); ++i) {
        const float intensity = intensities[i];
        if (intensity > 0.0f && !m_precip_load_attempted[i]) {
            m_precip_load_attempted[i] = true;
            m_precip_root = particle_data_root;
            m_precip_emitters[i] = add_emitter(particle_data_root / files[i], camera_position);
            if (m_precip_emitters[i] != kInvalidEmitter) {
                m_active_emitters.back().category = ParticleCategory::Weather;
            }
        }
        if (m_precip_emitters[i] == kInvalidEmitter)
            continue;
        set_emitter_origin(m_precip_emitters[i], camera_position);
        for (ActiveEmitter& emitter : m_active_emitters) {
            if (emitter.id == m_precip_emitters[i]) {
                emitter.spawn_scale = intensity;
                break;
            }
        }
    }
    // Retirement is decided in update() from the final per-frame state, so a layered
    // override that calls this setter again in the same frame cannot churn particles.
}

void ParticlePass::follow_rain_ground(const glm::vec3& camera_position,
                                      const ImpactSurface::Sampler& sample) {
    const auto rain =
        std::ranges::find(m_active_emitters, m_precip_emitters[0], &ActiveEmitter::id);
    if (rain == m_active_emitters.end() || rain->spawn_scale <= 0.0f) {
        return;
    }
    if (m_splash_emitter_index == kNoSplashEmitter && !m_splash_load_attempted) {
        m_splash_load_attempted = true;
        add_splash_emitter(m_precip_root / "precip_splash.json"); // invalidates `rain`
    }
    m_rain_ground.follow(camera_position, sample);
}

void ParticlePass::retire_switched_precipitation() {
    std::array<float, 2> scales{0.0f, 0.0f};
    std::array<ActiveEmitter*, 2> emitters{nullptr, nullptr};
    for (std::size_t i = 0; i < m_precip_emitters.size(); ++i) {
        if (m_precip_emitters[i] == kInvalidEmitter) {
            continue;
        }
        for (ActiveEmitter& emitter : m_active_emitters) {
            if (emitter.id == m_precip_emitters[i]) {
                emitters[i] = &emitter;
                scales[i] = emitter.spawn_scale;
                break;
            }
        }
    }
    for (std::size_t i = 0; i < emitters.size(); ++i) {
        if (emitters[i] == nullptr) {
            continue;
        }
        // A disabled type with live drops is retired only when the other type took over.
        // Disabling both lets drops age out naturally.
        if (scales[i] == 0.0f && scales[1 - i] > 0.0f && emitters[i]->precip_may_have_particles) {
            retire_emitter_particles(static_cast<uint32_t>(emitters[i] - m_active_emitters.data()));
            emitters[i]->precip_may_have_particles = false;
        }
    }
    for (std::size_t i = 0; i < emitters.size(); ++i) {
        if (emitters[i] != nullptr && scales[i] > 0.0f) {
            emitters[i]->precip_may_have_particles = true;
        }
    }
}

void ParticlePass::retire_emitter_particles(uint32_t emitter_index) {
    // The ring is bounded by kMaxInstances; scan only once per type switch.
    for (std::size_t slot = 0; slot < m_particles.size(); ++slot) {
        auto& particle = m_particles[slot];
        if (particle.alive && particle.emitter_index == emitter_index) {
            release_slot(slot);
            --m_live_count;
        }
    }
    // Prepared instance records may still contain the retired precipitation.
    m_frame_instance_count = 0;
}

uint32_t ParticlePass::add_splash_emitter(const std::filesystem::path& json_path) {
    // a splash burst is a normal emitter loaded with spawn_rate
    // forced to 0 -- it never self-emits; only rain-impact events spawn from it.
    // It carries no descriptor "enable" (spawn_rate 0), so it does not perturb
    // the deterministic emitter-descriptor snapshot.
    const uint32_t id = add_emitter(json_path, glm::vec3(0.0f));
    if (id == kInvalidEmitter) {
        return kInvalidEmitter;
    }
    m_splash_emitter_index = m_active_emitters.size() - 1;
    ActiveEmitter& splash = m_active_emitters[m_splash_emitter_index];
    splash.data.spawn_rate = 0.0f; // never self-emit
    splash.data.impact_splash = false;
    return id;
}

uint32_t ParticlePass::add_waterfall_spray(const std::filesystem::path& json_path,
                                           const glm::vec3& plunge_pos,
                                           float drop_height,
                                           float channel_width,
                                           std::size_t sheet_site) {
    // a waterfall spray emitter is a normal emitter anchored at the
    // plunge foot. After loading we re-shape its spawn box + emission rate to the
    // detected fall's geometry so a tall/wide fall throws a proportionally larger
    // mist plume. add_emitter applies world_origin = base + data.origin, so we
    // pass plunge_pos as the base and then widen the loaded spawn extent.
    const uint32_t id = add_emitter(json_path, plunge_pos);
    if (id == kInvalidEmitter) {
        return kInvalidEmitter;
    }
    ActiveEmitter& spray = m_active_emitters.back();
    spray.waterfall_spray = true;
    spray.category = ParticleCategory::Contact;
    spray.waterfall_site = sheet_site;
    spray.spawn_scale = sheet_site == kInvalidEmitter ? 1.0f : 0.0f;
    // Spawn box spans the channel width horizontally and a shallow band at the
    // plunge pool surface; clamp so the mist stays a plume, not a fog bank.
    const float half_w = std::clamp(channel_width * 0.6f, 1.5f, 8.0f);
    spray.data.origin_extent = glm::vec3(half_w, 0.5f, half_w);
    // Mist intensity scales with drop height (a taller fall aerates more water).
    const float intensity = std::clamp(drop_height / 8.0f, 0.5f, 4.0f);
    spray.baked_intensity = intensity;
    spray.authored_rise = spray.data.base_velocity.y;
    spray.data.spawn_rate *= intensity;
    // Bias the mist UPWARD/outward from the impact (against gravity) so it reads
    // as rising spray; keep the authored horizontal jitter for the fan-out.
    spray.data.base_velocity.y = std::max(spray.data.base_velocity.y, 1.5f * intensity);
    spray.data.wind_response = std::max(spray.data.wind_response, 0.4f); // mist drifts on wind
    return id;
}

void ParticlePass::bind_waterfall_frame(std::span<const Falls::Spray> selected) {
    // Keep existing bindings on distance-order changes. Release only the
    // retired sites, purging their particles in a single pass over the ring.
    std::array<bool, kMaxEmitters> retire{};
    std::array<bool, Falls::limit> bound{};
    bool purge = false;
    const auto bind = [](ActiveEmitter& emitter, const Falls::Spray& spray) {
        emitter.waterfall_site = spray.index;
        emitter.spray_displacement = spray.foot + emitter.data.origin - emitter.world_origin;
        emitter.landing_offset_y = 0;
        const float intensity = std::clamp(spray.drop / 8.f, .5f, 4.f);
        const float radius = std::clamp(spray.width * .6f, 1.5f, 8.f);
        emitter.data.origin_extent = {radius, .5f, radius};
        emitter.data.base_velocity.y = std::max(emitter.authored_rise, 1.5f * intensity);
        emitter.spawn_scale = spray.live * intensity / emitter.baked_intensity;
    };
    selected = selected.first(std::min(selected.size(), Falls::limit));
    for (std::size_t i = 0; i < m_active_emitters.size(); ++i) {
        auto& emitter = m_active_emitters[i];
        if (!emitter.waterfall_spray || emitter.waterfall_site == kInvalidEmitter)
            continue;
        auto it = std::ranges::find(selected, emitter.waterfall_site, &Falls::Spray::index);
        if (it != selected.end()) {
            bound[static_cast<std::size_t>(it - selected.begin())] = true;
            bind(emitter, *it);
        } else if (emitter.spawn_scale > 0) {
            retire[i] = true;
            purge = true;
            emitter.spawn_scale = 0;
            emitter.spawn_accumulator = 0;
        }
    }
    if (purge) {
        for (std::size_t slot = 0; slot < m_particles.size(); ++slot) {
            auto& particle = m_particles[slot];
            if (particle.alive && retire[particle.emitter_index]) {
                release_slot(slot);
                --m_live_count;
            }
        }
        m_frame_instance_count = 0;
    }
    std::size_t next = 0;
    for (auto& emitter : m_active_emitters) {
        if (!emitter.waterfall_spray || emitter.waterfall_site == kInvalidEmitter ||
            emitter.spawn_scale > 0)
            continue;
        while (next < selected.size() && bound[next])
            ++next;
        if (next == selected.size())
            break;
        bind(emitter, selected[next++]);
    }
}

void ParticlePass::set_waterfall_live_factors(std::span<const float> live_factors,
                                              std::span<const float> landing_offsets) {
    // At most kMaxEmitters, with one constant-time site lookup per bound spray.
    for (auto& emitter : m_active_emitters) {
        if (!emitter.waterfall_spray || emitter.waterfall_site == kInvalidEmitter) {
            continue;
        }
        emitter.landing_offset_y = emitter.waterfall_site < landing_offsets.size()
                                       ? landing_offsets[emitter.waterfall_site]
                                       : 0.0f;
        const float live = emitter.waterfall_site < live_factors.size()
                               ? live_factors[emitter.waterfall_site]
                               : 0.0f;
        emitter.spawn_scale = std::isfinite(live) ? std::clamp(live, 0.0f, 1.0f) : 0.0f;
    }
}

uint64_t
ParticlePass::derive_emitter_seed(uint64_t world_seed, uint64_t world_tick, uint32_t emitter_id) {
    // Pure function of world state + emitter identity. Mixing three splitmix64
    // rounds de-correlates seeds across ticks and emitters.
    uint64_t s = splitmix64(world_seed ^ 0xA24BAED4963EE407ull);
    s = splitmix64(s ^ (world_tick + 0x9E3779B97F4A7C15ull));
    s = splitmix64(s ^ (static_cast<uint64_t>(emitter_id) * 0xD1B54A32D192ED03ull));
    return s;
}

void ParticlePass::rebuild_emitter_descriptors(uint64_t world_seed, uint64_t world_tick) {
    m_descriptors.clear();
    m_descriptors.reserve(m_active_emitters.size());
    for (auto& emitter : m_active_emitters) {
        EmitterDescriptor d;
        d.id = emitter.id;
        d.type = emitter.data.type;
        // Quantize the world origin to integer millimetres so the descriptor is
        // a stable POD (no float bit-noise across runs).
        d.origin_region[0] = static_cast<int32_t>(std::lround(emitter.world_origin.x * 1000.0f));
        d.origin_region[1] = static_cast<int32_t>(std::lround(emitter.world_origin.y * 1000.0f));
        d.origin_region[2] = static_cast<int32_t>(std::lround(emitter.world_origin.z * 1000.0f));
        d.spawn_rate_milli = static_cast<uint32_t>(std::lround(emitter.data.spawn_rate * 1000.0f));
        d.rng_seed = derive_emitter_seed(world_seed, world_tick, emitter.id);
        d.enable = (emitter.data.loaded && emitter.data.spawn_rate > 0.0f) ? 1u : 0u;
        emitter.rng_seed = d.rng_seed;
        // Seed the render-only spawn RNG from the deterministic seed so the
        // render spawn pattern is reproducible (still never enters world_hash).
        if (emitter.rng_state == 0 || emitter.rng_state == 1) {
            emitter.rng_state = d.rng_seed != 0 ? d.rng_seed : 0x1234567890ABCDEFull;
        }
        m_descriptors.push_back(d);
    }
}

uint64_t ParticlePass::emitter_descriptor_hash() const {
    if (m_descriptors.empty()) {
        return Core::Fnv1a64(nullptr, 0, Core::kFnv1a64HistoricalBasis);
    }
    return Core::Fnv1a64(m_descriptors.data(),
                         m_descriptors.size() * sizeof(EmitterDescriptor),
                         Core::kFnv1a64HistoricalBasis);
}

void ParticlePass::spawn_from_emitter(ActiveEmitter& emitter, float dt) {
    if (!emitter.data.loaded || emitter.data.spawn_rate <= 0.0f || emitter.spawn_scale <= 0.0f) {
        return;
    }
    emitter.spawn_accumulator +=
        static_cast<double>(emitter.data.spawn_rate * emitter.spawn_scale) *
        static_cast<double>(dt);
    int to_spawn = static_cast<int>(emitter.spawn_accumulator);
    if (to_spawn <= 0) {
        return;
    }
    emitter.spawn_accumulator -= static_cast<double>(to_spawn);
    to_spawn = std::min(to_spawn, static_cast<int>(kMaxInstances));

    const uint32_t emitter_index = static_cast<uint32_t>(&emitter - m_active_emitters.data());
    auto origin = emitter.world_origin + emitter.spray_displacement;
    origin.y += emitter.landing_offset_y;
    m_quota.of(emitter.category).requested += static_cast<uint32_t>(to_spawn);
    for (int i = 0; i < to_spawn; ++i) {
        const auto slot = claim_slot(
            emitter.category, static_cast<uint32_t>(to_spawn - i), emitter.ambient_scope);
        if (slot == kMaxInstances) {
            return;
        }
        Particle& p = m_particles[slot];
        p.age = 0.0f;
        p.lifetime = emitter.data.lifetime;
        p.emitter_index = emitter_index;
        p.pos = origin + glm::vec3(rng_signed(emitter.rng_state) * emitter.data.origin_extent.x,
                                   rng_signed(emitter.rng_state) * emitter.data.origin_extent.y,
                                   rng_signed(emitter.rng_state) * emitter.data.origin_extent.z);
        p.prev_pos = p.pos;
        p.vel = emitter.data.base_velocity + glm::vec3(rng_signed(emitter.rng_state),
                                                       rng_signed(emitter.rng_state),
                                                       rng_signed(emitter.rng_state)) *
                                                 emitter.data.velocity_jitter;
    }
}

void ParticlePass::spawn_splash_burst(const glm::vec3& world_pos,
                                      int count,
                                      ActiveEmitter& splash_template,
                                      ParticleCategory category) {
    // Render-only: emit `count` short-lived splash particles at the impact point.
    const uint32_t splash_index =
        static_cast<uint32_t>(&splash_template - m_active_emitters.data());
    m_quota.of(category).requested += static_cast<uint32_t>(count);
    for (int i = 0; i < count; ++i) {
        const auto slot = claim_slot(category, static_cast<uint32_t>(count - i));
        if (slot == kMaxInstances) {
            return;
        }
        Particle& p = m_particles[slot];
        p.age = 0.0f;
        p.lifetime = splash_template.data.lifetime;
        p.emitter_index = splash_index;
        p.pos = world_pos + glm::vec3(rng_signed(splash_template.rng_state) * 0.15f,
                                      0.02f,
                                      rng_signed(splash_template.rng_state) * 0.15f);
        p.prev_pos = p.pos;
        // Outward + upward spray (a tiny crown), no wind response.
        p.vel =
            splash_template.data.base_velocity + glm::vec3(rng_signed(splash_template.rng_state),
                                                           rng_unit(splash_template.rng_state),
                                                           rng_signed(splash_template.rng_state)) *
                                                     splash_template.data.velocity_jitter;
    }
}

void ParticlePass::update(float dt) {
    m_frame_instance_count = 0;
    m_update_slot_visits = 0;
    m_quota.begin_update();
    m_quota.of(ParticleCategory::Effect).live = 0;
    if (m_particles.empty() || (m_active_emitters.empty() && m_effect_instances.empty())) {
        m_live_count = 0;
        return;
    }

    // 1. Spawn (render-only). Retire switched-off precipitation first, from the state
    // left by every set_precipitation call this frame.
    retire_switched_precipitation();
    for (auto& emitter : m_active_emitters) {
        spawn_from_emitter(emitter, dt);
    }

    // 2. Integrate motion + age, build this frame's instance and motion-history records.
    m_ring_cursor = (m_ring_cursor + 1) % kRingFrames;
    InstanceRecord* dst = m_buffers.mapping(m_ring_cursor);
    HistoryRecord* history_dst = m_buffers.history_mapping(m_ring_cursor);
    if (dst == nullptr || history_dst == nullptr) {
        m_effect_instances.clear();
        return;
    }

    // collect impact-splash spawn points this frame, then emit them
    // after the integration loop (so we never mutate the ring while iterating it).
    auto& impacts = m_active_slots->impacts;
    impacts.clear();

    std::size_t live = 0;
    std::size_t written = 0;
    for (auto slot = m_active_slots->next(0); slot < kMaxInstances;
         slot = m_active_slots->next(slot + 1)) {
        ++m_update_slot_visits;
        auto& p = m_particles[slot];
        p.age += dt;
        if (p.age >= p.lifetime) {
            release_slot(slot);
            continue;
        }

        const ActiveEmitter& emitter = m_active_emitters[p.emitter_index];

        //  WIND-ADVECTION (render-only). Apply the per-frame wind velocity
        // scaled by the emitter's wind_response, so rain/snow SLANT in storms.
        // wind_response == 0 leaves magical/splash particles unaffected.
        const glm::vec3 advected_vel = p.vel + m_wind_velocity * emitter.data.wind_response;
        const bool had_prev = p.has_prev_pos;
        if (had_prev) {
            p.prev_pos = p.pos;
        }
        p.pos += advected_vel * dt;
        if (!had_prev) {
            p.prev_pos = p.pos;
            p.has_prev_pos = true;
        }

        //  IMPACT SPLASH. A descending precip particle that crosses the
        // emitter's impact plane spawns a splash burst and dies (depth/ground
        // impact -- the soft-particle depth fade in the frag shader handles the
        // G-buffer surface intersection visually; this is the spray response).
        // Live rain lands on the followed ground; where that is unknown the
        // height is NaN and the drop keeps falling.
        const float impact_y = emitter.data.impact_splash &&
                                       p.category == ParticleCategory::Weather &&
                                       m_rain_ground.active()
                                   ? m_rain_ground.height(p.pos.x, p.pos.z)
                                   : emitter.data.impact_plane_y;
        if (emitter.data.impact_splash && advected_vel.y < 0.0f && p.pos.y <= impact_y &&
            m_splash_emitter_index != kNoSplashEmitter) {
            impacts.push_back({.pos = {p.pos.x, impact_y, p.pos.z}, .source = p.category});
            release_slot(slot);
            continue;
        }
        ++live;

        const float life_t = p.age / p.lifetime;

        // Streak orientation: for elongated emitters (rain, streak_aspect > 1) the
        // billboard is rotated to align with the SCREEN-projected velocity, so a
        // wind-slanted velocity renders a diagonal streak and a calm velocity a
        // vertical one. The frag-shader quad stays square; the visible slant comes
        // from this rotation + the wind-advected spatial envelope of the field.
        float rotation = life_t * 6.2831853f;
        // SCREEN-projected streak orientation. The old
        // code fed RAW WORLD velocity (advected_vel.x/.y) into atan2 and elongated the
        // billboard along that fixed screen axis regardless of where the camera looked.
        // Looking DOWN, a falling drop (world -Y) still painted a full-length vertical
        // screen streak -> a uniform grey vertical veil/haze that read as static, not
        // rain. The fix projects the world velocity onto the camera screen plane
        // (right/up) so the streak follows its true on-screen motion: end-on rain
        // (looking down) projects to a near-zero screen vector and collapses to a
        // short droplet, while side-on rain stays a vertical streak. Render-only .
        float screen_vel_scale = 1.0f; // 1 = full streak; <1 shrinks toward a droplet
        if (emitter.data.streak_aspect > 1.0f) {
            if (m_have_view_basis) {
                const float sx = glm::dot(advected_vel, m_view_right);
                const float sy = glm::dot(advected_vel, m_view_up);
                const float screen_speed = std::sqrt(sx * sx + sy * sy);
                const float world_speed =
                    std::sqrt(advected_vel.x * advected_vel.x + advected_vel.y * advected_vel.y +
                              advected_vel.z * advected_vel.z);
                // atan2(screen-right, screen-up): a vertical on-screen fall -> 0; wind
                // shear or an oblique view tilts it. NDC y grows UP and the vertex
                // stage elongates along +up, so this lines the streak up with motion.
                rotation = std::atan2(-sx, sy);
                // How much of the motion is actually visible on screen. When the drop
                // travels almost straight at/away from the camera (looking down/up),
                // this drops toward 0 and the streak shortens to a droplet instead of
                // a fake vertical bar. Smoothstep so side-on rain stays full-length.
                if (world_speed > 1e-4f) {
                    const float frac = std::clamp(screen_speed / world_speed, 0.0f, 1.0f);
                    screen_vel_scale = frac;
                }
            } else {
                const float horiz = advected_vel.x;
                const float vert = advected_vel.y;
                rotation = std::atan2(-horiz, vert);
            }
        }

        InstanceRecord& rec = dst[written];
        rec.pos[0] = p.pos.x;
        rec.pos[1] = p.pos.y;
        rec.pos[2] = p.pos.z;
        rec.size = emitter.data.size_curve.sample(life_t);
        rec.color[0] = to_unorm8(emitter.data.r_curve.sample(life_t));
        rec.color[1] = to_unorm8(emitter.data.g_curve.sample(life_t));
        rec.color[2] = to_unorm8(emitter.data.b_curve.sample(life_t));
        float alpha = emitter.data.a_curve.sample(life_t);
        if (p.emitter_index == m_ambient_emitter_index)
            alpha *=
                AmbientMoteFade(glm::distance(p.pos, emitter.world_origin - emitter.data.origin));
        rec.color[3] = to_unorm8(alpha);
        rec.atlas_layer = emitter.data.atlas_layer;
        // Pack rotation as snorm8 (angle/pi in [-1,1]) and the per-emitter streak
        // aspect as unorm8 (aspect/kMaxStreakAspect). Round particles carry aspect
        // 1 -> a square billboard; rain carries streak_aspect > 1 -> the vertex
        // stage elongates the velocity-aligned quad into a streak.
        const float angle_norm =
            std::clamp(rotation * (1.0f / 3.14159265358979323846f), -1.0f, 1.0f);
        // Dust has a radial mask, so its orientation does not affect scattering.
        rec.rotation = p.emitter_index == m_ambient_emitter_index || emitter.data.lit_dust
                           ? std::numeric_limits<int8_t>::min()
                           : static_cast<int8_t>(std::lround(angle_norm * 127.0f));
        // The authored shutter-length aspect follows projected fall velocity.
        // Horizontal wind tilts the streak; it does not invent vertical stretch.
        float effective_aspect = emitter.data.streak_aspect;
        // shrink the streak toward a round droplet as
        // its on-screen motion vanishes (camera looking along the fall direction), so
        // down-pitched rain reads as droplets, not a fake vertical grey veil. Lerp
        // the elongation back toward 1 (square) by the screen-velocity scale; side-on
        // framings keep screen_vel_scale ~1 so the wind-slant streaks are untouched.
        if (emitter.data.streak_aspect > 1.0f) {
            effective_aspect = 1.0f + (effective_aspect - 1.0f) * screen_vel_scale;
        }
        const float aspect_norm = std::clamp(effective_aspect / kMaxStreakAspect, 0.0f, 1.0f);
        rec.streak = static_cast<uint8_t>(std::lround(aspect_norm * 255.0f));
        HistoryRecord& history = history_dst[written];
        history.prev_pos[0] = p.prev_pos.x;
        history.prev_pos[1] = p.prev_pos.y;
        history.prev_pos[2] = p.prev_pos.z;
        history.has_history = had_prev ? 1.0f : 0.0f;
        ++written;
        if (written >= kMaxInstances) {
            break;
        }
    }

    // Splash spawning updates this count, including ring-slot eviction.
    m_live_count = live;
    // Emit splash bursts for this frame's impacts (bounded; a few particles each).
    if (!impacts.empty() && m_splash_emitter_index != kNoSplashEmitter) {
        ActiveEmitter& splash = m_active_emitters[m_splash_emitter_index];
        // Sub-sample impacts so a dense storm does not flood the ring with splash
        // particles (every 4th impact yields a small crown).
        for (std::size_t i = 0; i < impacts.size(); i += 4) {
            spawn_splash_burst(impacts[i].pos,
                               3,
                               splash,
                               impacts[i].source == ParticleCategory::Authored
                                   ? ParticleCategory::Authored
                                   : ParticleCategory::Contact);
        }
    }

    m_frame_instance_count = written;
    append_effect_instances(dst, history_dst);
    m_buffers.publish(m_ring_cursor, m_frame_instance_count);
    report_new_refusals();
}

ParticlePass::CallerState ParticlePass::CallerState::QueryExternal() {
    return {.cull_enabled = Rhi::culling_enabled()};
}

void ParticlePass::apply_blend_state() {
    Rhi::apply_particle_blend();
}

std::size_t ParticlePass::execute_external(const RenderContext& ctx, const Camera& camera) {
    LUMIN_PROFILE_ZONE_N("GL ParticlePass.execute_external");
    Rhi::ScopedDebugMarker group("particles");
    return execute(ctx, camera, CallerState::QueryExternal());
}

std::size_t
ParticlePass::execute(const RenderContext& ctx, const Camera& camera, const CallerState& caller) {
    LUMIN_PROFILE_ZONE_N("GL ParticlePass.execute");
    const bool geometry_expanded =
        m_geometry_expansion && m_geometry_shader && m_geometry_shader->IsValid();
    Shader* active_shader = geometry_expanded ? m_geometry_shader.get() : m_shader.get();
    // No-op (zero draw work) when nothing to render: keeps existing visual gates
    // byte-stable.
    if (!active_shader || !active_shader->IsValid() || m_frame_instance_count == 0 ||
        !m_buffers.handle()) {
        return 0;
    }

    if (!ctx.fullscreen.scene.target) {
        return 0;
    }

    // One batch in pool order. Rain and splash select alpha coverage in
    // the fragment stage. Dust always scales the destination colour.
    bool any_alpha = false;
    for (const auto& e : m_active_emitters) {
        if (e.data.loaded && e.data.blend == BlendMode::AlphaBlend) {
            any_alpha = true;
            break;
        }
    }
    auto& registry = ctx.registry ? *ctx.registry : m_external;
    const auto inputs = Rhi::draw_inputs(ctx, registry);
    static constexpr std::array matrix_names{"u_lightSpaceMatrices[0]",
                                             "u_lightSpaceMatrices[1]",
                                             "u_lightSpaceMatrices[2]",
                                             "u_lightSpaceMatrices[3]"};
    const bool dust_lighting = m_ambient_emitter_index != kMaxEmitters && ctx.shadow_depth_array &&
                               ctx.gbuffer_normal && ctx.gbuffer_albedo &&
                               ctx.light_space_matrices &&
                               ctx.light_space_matrices->size() >= matrix_names.size();
    const bool motion_valid = static_cast<bool>(inputs.motion) && ctx.prev_view_proj_valid;
    const auto write = [&](Rhi::ProgramHandle program) {
        const glm::mat4 unjittered_projection = ReversedZPerspective(
            glm::radians(camera.Zoom),
            static_cast<float>(ctx.screen_width) / static_cast<float>(ctx.screen_height),
            camera.GetNearPlane(),
            camera.GetFarPlane());
        glm::mat4 projection = unjittered_projection;
        if (ctx.taau_jitter_ndc != glm::vec2(0.0f)) {
            projection[2][0] += ctx.taau_jitter_ndc.x;
            projection[2][1] += ctx.taau_jitter_ndc.y;
        }
        const glm::mat4 view = camera.GetViewMatrix();
        const glm::vec3 prev_right = m_have_view_basis ? m_view_right : camera.Right;
        const glm::vec3 prev_up = m_have_view_basis ? m_view_up : camera.Up;
        // cache the camera screen basis so next frame's
        // update can orient rain streaks by SCREEN-projected velocity (kills the
        // grey vertical-veil haze when looking down). update->execute run back to
        // back on the same camera, so a one-frame-stale basis is imperceptible.
        if (!ctx.frozen_replay) {
            m_view_right = camera.Right;
            m_view_up = camera.Up;
            m_view_forward = camera.Front;
            m_have_view_basis = true;
        }
        Rhi::set_uniform(program, "u_view", view);
        Rhi::set_uniform(program, "u_projection", projection);
        Rhi::set_uniform(program, "u_geomExpand", geometry_expanded ? 1 : 0);
        Rhi::set_uniform(program, "u_motionValid", motion_valid ? 1 : 0);
        if (motion_valid) {
            Rhi::set_uniform(program, "u_unjitteredViewProj", unjittered_projection * view);
            Rhi::set_uniform(program, "u_prevViewProj", ctx.prev_view_proj);
            Rhi::set_uniform(program, "u_prevCameraRight", prev_right);
            Rhi::set_uniform(program, "u_prevCameraUp", prev_up);
        }
        Rhi::set_uniform(program, "u_cameraRight", camera.Right);
        Rhi::set_uniform(program, "u_cameraUp", camera.Up);
        Rhi::set_uniform(program, "u_cameraPos", camera.Position);
        // the per-frame wall-clock SNAPSHOT (Group K ctx.time_seconds), not a
        // live glfwGetTime read — dispatch must be bit-idempotent per prepared frame.
        Rhi::set_uniform(program, "u_time", ctx.time_seconds);
        Rhi::set_uniform(program,
                         "u_screenSize",
                         glm::vec2(static_cast<float>(ctx.internal_w()),
                                   static_cast<float>(ctx.internal_h()))); // internal scene extent
        Rhi::set_uniform(program, "u_nearPlane", camera.GetNearPlane());
        Rhi::set_uniform(program, "u_farPlane", camera.GetFarPlane());

        // Forward lighting: sun + ambient + the nearest few point lights.
        Rhi::set_uniform(program, "u_sunDirection", ctx.sun.direction);
        Rhi::set_uniform(program, "u_sunColor", ctx.sun.color);
        Rhi::set_uniform(program, "u_sunIntensity", ctx.sun.intensity);
        Rhi::set_uniform(program, "u_ambientColor", ctx.sky_ambient_color);
        Rhi::set_uniform(program, "u_alphaBlendBatch", any_alpha ? 1 : 0);

        // Fixed names use the per-program cache, including capture variants.
        // Shader::Reload clears it only after a successful link; replacement owns a new cache.
        struct PointLightNames {
            const char* position;
            const char* color;
            const char* radius;
            const char* intensity;
        };
        static constexpr std::array<PointLightNames, 4> light_names{{
            {"u_pointLights[0].position",
             "u_pointLights[0].color",
             "u_pointLights[0].radius",
             "u_pointLights[0].intensity"},
            {"u_pointLights[1].position",
             "u_pointLights[1].color",
             "u_pointLights[1].radius",
             "u_pointLights[1].intensity"},
            {"u_pointLights[2].position",
             "u_pointLights[2].color",
             "u_pointLights[2].radius",
             "u_pointLights[2].intensity"},
            {"u_pointLights[3].position",
             "u_pointLights[3].color",
             "u_pointLights[3].radius",
             "u_pointLights[3].intensity"},
        }};
        const int max_lights = static_cast<int>(light_names.size());
        int light_count = std::min(static_cast<int>(ctx.point_lights->size()), max_lights);
        Rhi::set_uniform(program, "u_pointLightCount", light_count);
        for (int i = 0; i < light_count; ++i) {
            const PointLight& l = (*ctx.point_lights)[static_cast<std::size_t>(i)];
            const auto& names = light_names[static_cast<std::size_t>(i)];
            Rhi::set_uniform(program, names.position, l.position);
            Rhi::set_uniform(program, names.color, l.color);
            Rhi::set_uniform(program, names.radius, l.radius);
            Rhi::set_uniform(program, names.intensity, l.intensity);
        }

        Rhi::set_uniform(program, "u_sceneDepth", 0);
        Rhi::set_uniform(
            program, "u_cascadeSplits", dust_lighting ? ctx.cascade_splits : glm::vec4(0));
        if (dust_lighting) {
            Rhi::set_uniform(
                program, "u_dustClipToWorld", glm::inverse(view) * ctx.gbuffer_inverse_projection);
            for (std::size_t i = 0; i < matrix_names.size(); ++i)
                Rhi::set_uniform(program, matrix_names[i], (*ctx.light_space_matrices)[i]);
        }
    };
    using Rhi::SampledTexture;
    const Rhi::ParticleDraw draw{
        .resources = registry,
        .target = inputs.shared.scene.target,
        .extent = {ctx.internal_w(), ctx.internal_h()},
        .program = active_shader->handle(),
        .geometry = m_buffers.handle(),
        .ring = m_ring_cursor,
        .count = m_frame_instance_count,
        .cull_enabled = caller.cull_enabled != 0,
        .textures = {SampledTexture{"u_sceneDepth", inputs.shared.sampled_depth},
                     SampledTexture{"u_shadowCascades",
                                    dust_lighting ? inputs.shadows : Rhi::TextureHandle{},
                                    Rhi::ViewDimension::Array2D,
                                    !dust_lighting},
                     SampledTexture{"u_dustNormal",
                                    dust_lighting ? inputs.normal : Rhi::TextureHandle{},
                                    Rhi::ViewDimension::Image2D,
                                    !dust_lighting},
                     SampledTexture{"u_dustAlbedo",
                                    dust_lighting ? inputs.albedo : Rhi::TextureHandle{},
                                    Rhi::ViewDimension::Image2D,
                                    !dust_lighting}},
        .write = Rhi::ParameterWriter(write),
        .diagnostic_source = active_shader,
        .motion_target = inputs.motion,
        .topology = geometry_expanded ? Rhi::ParticleTopology::GeometryPoints
                                      : Rhi::ParticleTopology::BillboardStrip};
    if (!Rhi::current_device().graphics().draw_particles(draw))
        return 0;
    return m_frame_instance_count;
}

} // namespace Luminumbra::Rendering
