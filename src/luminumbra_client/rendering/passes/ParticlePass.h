#pragma once

#include "../EffectAnchors.h"
#include "../FallFrame.h"
#include "../ImpactSurface.h"
#include "../ParticleQuota.h"
#include "../RenderContext.h"
#include "../RenderFrameTypes.h"
#include "../RenderResourceRegistry.h"
#include "../rhi/ParticleDraw.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <glm/glm.hpp>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

class Camera;
class Shader;

// ===========================================================================
//  GPU particle framework.
//
// A transparent, forward-lit, billboarded particle system slotted AFTER the
// SkyboxPass and BEFORE the final blit. It blends emissive particles into the
// lit HDR (RGBA16F) lighting target, reading the G-buffer depth for
// soft-particle alpha fade (and for spawn-region clip).
//
// DESIGN (pinned, documented design):
//  - FIXED-CAPACITY, persistent-mapped instance buffer (the same
//    glBufferStorage + GL_MAP_PERSISTENT|COHERENT pattern as the
//    ChunkGeometryPool). NOT compute / transform feedback.
//  - Global pool: 65,536 instances, ring-recycled (oldest evicted on overflow).
//  - 256 concurrent emitters max.
//  - Instance stride 24 B:
//        pos        3 * f32  (12 B)
//        size       1 * f32  ( 4 B)
//        color      rgba8    ( 4 B)
//        atlasLayer u16      ( 2 B)
//        rotation   f16      ( 2 B)
//  - Instanced draw: 4 verts/instance (gl_VertexID quad expansion in the vertex
//    shader); no geometry shader (the Shader class is vert+frag only). The
//    billboard expansion + emissive shading that previously lived in
//    magical_particles.{geom,frag} is re-homed onto this framework.
//
// DETERMINISM SURFACE (regression review, CRITICAL):
//  - The EMITTER SCHEDULE is sim-deterministic. An EmitterDescriptor
//    {id, type, origin-region, spawn-rate, rng_seed, enable} is a pure function
//    of world state at a tick; rng_seed is derived deterministically from world
//    state (see derive_emitter_seed). The descriptor SET is the snapshot
//    surface for the determinism gate.
//  - Particle MOTION (per-particle position/velocity/age) is. It is
//    driven by render time, never enters world_hash, and is never snapshotted.
//  - ONE-WAY RULE: this subsystem reads sim/world state but NEVER writes back
//    into any sim/world_hash input.
// ===========================================================================
class ParticlePass {
public:
    struct CallerState {
        u8 cull_enabled = 0;
        static CallerState QueryExternal();
    };
    // --- Pinned capacities (documented design). ---
    static constexpr std::size_t kMaxInstances =
        Rhi::ParticleBuffers::kMaxInstances;         // global ring pool
    static constexpr std::size_t kMaxEmitters = 256; // concurrent emitters
    // Instance stride: pos(12) + size(4) + color(4) + atlasLayer(2) + rot(1) +
    // aspect(1). : the final 2-byte slot, formerly a
    // single f16 rotation, now packs an snorm8 rotation (angle/pi in [-1,1]) plus
    // a unorm8 streak ELONGATION (so rain renders as a stretched velocity-aligned
    // streak, not a round dot). The 24-byte stride + 24-byte static_assert are
    // unchanged, so the ParticleDeterminism InstanceRecordIs24Bytes contract holds.
    static constexpr std::size_t kInstanceStride = 24;
    // Streak aspect quantization: aspect in [1, ~16] -> unorm8 (aspect/16*255).
    static constexpr float kMaxStreakAspect = 16.0f;
    // A mote right before the camera would draw as a large white disc.
    static float AmbientMoteFade(float camera_metres);
    // Double-buffer the persistent mapping so the CPU writes frame N+1 while the
    // GPU may still be reading frame N (avoids a coherent-write hazard).
    static constexpr std::size_t kRingFrames = Rhi::ParticleBuffers::kRingFrames;

    // Packed 24-byte instance record (matches the GL vertex-attribute layout).
    // Trivially copyable; written straight into the persistent mapping.
    using InstanceRecord = Rhi::ParticleInstance;
    static_assert(sizeof(InstanceRecord) == kInstanceStride,
                  "particle instance must be 24 bytes (documented design)");
    using HistoryRecord = Rhi::ParticleMotionHistory;
    static_assert(sizeof(HistoryRecord) == 16,
                  "particle history record must stay a fixed 16-byte POD");

    // Engine-generic curve over normalized life [0,1] sampled at N control
    // points (the emitter DATA owns the values; the engine only knows the
    // schema). Linear interpolation between control points.
    static constexpr std::size_t kCurvePoints = 5;
    struct Curve {
        std::array<float, kCurvePoints> points{{1.0f, 1.0f, 1.0f, 1.0f, 1.0f}};
        float sample(float t) const;
    };

    enum class BlendMode : uint8_t {
        Additive = 0, // emissive glow (default for magical particles)
        AlphaBlend,   // standard transparency
    };

    // Emitter DATA loaded from data/common/particles/*.json. The engine knows
    // only this schema; the values are game content.
    struct EmitterData {
        std::string name;
        uint32_t type = 0;             // shader shape selector (0..3)
        float spawn_rate = 0.0f;       // particles / second
        float lifetime = 1.0f;         // seconds
        glm::vec3 origin{0.0f};        // emission region centre (world)
        glm::vec3 origin_extent{0.0f}; // half-extents of the spawn box
        glm::vec3 base_velocity{0.0f};
        float velocity_jitter = 0.0f;
        Curve size_curve; // size over normalized life
        Curve r_curve;    // colour r/g/b/a over normalized life
        Curve g_curve;
        Curve b_curve;
        Curve a_curve;
        uint16_t atlas_layer = 0;
        BlendMode blend = BlendMode::Additive;
        //  ( precipitation): wind-advection + streak + splash extensions.
        // wind_response scales how much the per-frame wind velocity (set via
        // set_wind) is applied to this emitter's particles -- rain/snow slant with
        // wind; magical emitters default to 0 (unaffected). streak_aspect drives
        // the billboard elongation along the velocity direction (>1 = a rain
        // streak; 1 = a round flake). impact_splash converts a particle that
        // descends past impact_plane_y into a short splash burst (depth/ground
        // impact). All render-only -- NONE of these touch world_hash.
        float wind_response = 0.0f;
        float streak_aspect = 1.0f;
        bool impact_splash = false;
        float impact_plane_y = 0.0f;
        // Dust that only scatters scene light, like the ambient motes, instead of
        // glowing by itself. Needs the ambient motes emitter to be registered.
        bool lit_dust = false;
        bool loaded = false;
    };

    // One instance prepared outside the pool, with its previous world position.
    struct EffectInstance {
        InstanceRecord record{};
        HistoryRecord history{};
    };

    // Sim-deterministic emitter descriptor: the snapshot surface for the gate.
    // POD, trivially serializable byte-for-byte. NOTHING here depends on render
    // time or particle motion.
#pragma pack(push, 1)
    struct EmitterDescriptor {
        uint32_t id = 0;               // stable emitter id
        uint32_t type = 0;             // shape selector
        int32_t origin_region[3]{};    // quantized world region (mm) -> integer
        uint32_t spawn_rate_milli = 0; // spawn_rate * 1000, quantized to integer
        uint64_t rng_seed = 0;         // derived deterministically from world state
        uint32_t enable = 0;           // 0/1
    };
#pragma pack(pop)
    static_assert(sizeof(EmitterDescriptor) == 36,
                  "emitter descriptor must stay a fixed-size POD for byte-equal snapshots");

    ParticlePass();
    ~ParticlePass();

    void init_shader(const std::filesystem::path& root_path);
    void init_geometry_shader(const std::filesystem::path& root_path);
    void init_buffers();
    void destroy_buffers();
    void reset_shader();

    const std::unique_ptr<Shader>& shader() const {
        return m_shader;
    }
    const std::unique_ptr<Shader>& geometry_shader() const {
        return m_geometry_shader;
    }
    void set_geometry_expansion(bool enabled) {
        m_geometry_expansion = enabled;
    }
    bool geometry_expansion() const {
        return m_geometry_expansion;
    }
    u32 vao() const {
        return m_buffers.vao();
    }
    u32 instance_buffer(std::size_t ring) const {
        return m_buffers.instance_buffer(ring % kRingFrames);
    }
    u32 history_buffer(std::size_t ring) const {
        return m_buffers.history_buffer(ring % kRingFrames);
    }
    uint64_t history_allocations() const {
        return m_buffers.history_allocations();
    }
    uint64_t history_storage_bytes() const {
        return m_buffers.history_storage_bytes();
    }
    bool has_emitters() const {
        return !m_active_emitters.empty();
    }
    std::size_t live_particle_count() const {
        return m_live_count;
    }
    // Render-only rain, snow and impact splashes; excludes ambient and waterfall particles.
    std::size_t live_precipitation_particle_count() const;
    // Slots examined by the most recent update, including particles that die.
    // Constant-time, render-only work diagnostic; no particle storage is exposed.
    std::size_t update_slot_visits() const {
        return m_update_slot_visits;
    }
    // Render-only diagnostic copy in pool order, bounded by kMaxInstances.
    // Reports ownership and motion without exposing mutable particle storage.
    struct LiveParticleState {
        glm::vec3 pos{0.0f};
        glm::vec3 vel{0.0f};
        float age = 0.0f;
        float lifetime = 1.0f;
        uint32_t emitter_index = 0;
    };
    std::vector<LiveParticleState> live_particle_states() const;
    // the instance count update prepared for this
    // frame, exposed so RenderPipeline::capture_particle_parity can assert
    // execute's return value (the relocated stat source) without friending the
    // pass.
    std::size_t frame_instance_count() const {
        return m_frame_instance_count;
    }

    // --- Emitter lifecycle (game-data driven). ---
    // Loads an emitter descriptor from data/common/particles/<file>. Returns the
    // emitter id, or kInvalidEmitter on failure.
    static constexpr uint32_t kInvalidEmitter = 0xFFFFFFFFu;
    uint32_t add_emitter(const std::filesystem::path& json_path, const glm::vec3& world_origin);
    void clear_emitters();
    // Seeds the spawn pattern of every present and later emitter from the world,
    // so equal worlds and time steps produce equal frames. Repeating the same
    // seed is a no-op. Without it emitters keep the fixed fallback stream.
    void set_world_seed(uint64_t world_seed);
    // Replaces the host instances drawn by the next update() and by that update
    // only, so an effect that stops submitting cannot leave stale instances.
    // Lit dust (rotation -128) needs the ambient motes emitter to be registered.
    void set_effect_instances(std::span<const EffectInstance> instances);
    // Live population and refusals per category for the most recent update.
    const ParticleQuotaTelemetry& quota_telemetry() const {
        return m_quota;
    }
    // Remove the previous world's waterfall spray and its live particles,
    // preserving other emitters and their particle/template indices.
    void clear_waterfall_spray();

    // The pass owns this cache: full clears invalidate it, spray removal remaps it.
    // Repeated updates recenter it in constant time; failed loads can be retried.
    void update_ambient_motes(const std::filesystem::path& root_path,
                              const glm::vec3& camera_position);

    //  RE-CENTER an existing emitter's spawn region on a
    // new base origin (render-only). `base_origin` is the same un-offset world
    // anchor that add_emitter takes -- the emitter's data.origin (e.g. the rain
    // column's [0,22,0] height offset) is re-applied internally so the spawn box
    // keeps its authored height above the anchor. The precipitation scenario calls
    // this every frame with the LIVE camera position so the rain volume FOLLOWS
    // the moving camera: new drops always spawn AROUND/ABOVE the viewer and fall
    // straight past it, while in-flight drops keep their existing trajectories.
    // No-op for an unknown id. Touches only render state -- never world_hash.
    void set_emitter_origin(uint32_t emitter_id, const glm::vec3& base_origin);
    // Render-only presentation intensity scale for an existing emitter (0 pauses new spawns
    // while keeping live particles in flight). No-op for unknown ids; never touches world_hash.
    void set_emitter_spawn_scale(uint32_t emitter_id, float scale);

    // Live weather owns at most one rain and one snow emitter. Changing intensity
    // stops/starts emission without clearing unrelated particles; in-flight drops
    // keep their world positions when the camera moves. Switching precipitation
    // type retires the disabled type at the next update(), from the final intensities
    // of the frame, so layered overrides that call this again do not churn particles;
    // disabling both lets drops age out naturally.
    // Reset by clear_emitters.
    void set_precipitation(const std::filesystem::path& particle_data_root,
                           const glm::vec3& camera_position,
                           float rain_intensity,
                           float snow_intensity);

    // While live weather rains, keeps the splash template registered and follows
    // the ground and water around the camera, so drops land and splash there
    // instead of at the authored impact plane. Call after set_precipitation.
    void follow_rain_ground(const glm::vec3& camera_position, const ImpactSurface::Sampler& sample);

    // registers a SPLASH emitter (a zero-spawn-rate burst template)
    // that impact_splash particles trigger when they reach the impact plane. The
    // emitter's spawn_rate is forced to 0 so it produces nothing on its own --
    // only impact events spawn from it. Returns its emitter id (or kInvalidEmitter).
    // Render-only; the splash template carries NO descriptor enable (spawn_rate 0).
    uint32_t add_splash_emitter(const std::filesystem::path& json_path);

    // registers a waterfall SPRAY/MIST emitter at a detected fall.
    // Loads the spray emitter data and orients its spawn box at the plunge foot
    // (`plunge_pos`), scaling the spawn extent + spawn rate with the fall's
    // `drop_height` and `channel_width` so a taller/wider fall throws more mist.
    // The mist drifts upward and outward from the impact (the authored
    // base_velocity is biased away from gravity). Returns the emitter id (or
    // kInvalidEmitter).  dressing on a world-deterministic site: the
    // spray MOTION is render-time, never hashed (one-way, regression review).
    uint32_t add_waterfall_spray(const std::filesystem::path& json_path,
                                 const glm::vec3& plunge_pos,
                                 float drop_height,
                                 float channel_width,
                                 std::size_t sheet_site = kInvalidEmitter);

    // The camera selection can change independently of the baked descriptors.
    void bind_waterfall_frame(std::span<const Falls::Spray> selected);

    // Emitters at the frame's selected anchors, most important first. An anchor
    // that is missing or does not fit retires with its particles; a kept one
    // follows its parent. Live waterfall spray takes its share of the budget
    // first. Anchored particles use the ambient quota, biome anchors by biome.
    static constexpr std::size_t kMaxPlaceEmitters = 64; // spray sites and anchors
    // Idle emitters are reused, so the pool holds one extra per emitter file.
    static constexpr std::size_t kMaxAnchorFiles = 16;
    static constexpr std::size_t kAnchorPool = kMaxPlaceEmitters + kMaxAnchorFiles;
    struct AnchorStats {
        std::size_t bound = 0;
        std::size_t retired = 0;
        std::size_t refused_budget = 0; // more anchors than place emitters
        std::size_t refused_file = 0;   // unreadable file, or too many files
    };
    void bind_effect_anchors(const std::filesystem::path& particle_data_root,
                             std::span<const EffectAnchor> ranked);
    const AnchorStats& anchor_stats() const { // of the latest bind
        return m_anchor_stats;
    }

    // Site identity travels with the emitter through spray compaction. Unbound
    // standalone emitters retain their authored intensity; missing bound sites
    // stop spawning. Existing particles retain their remaining lifetime.
    // The landing displacement moves future spray only. Descriptors retain
    // their deterministic generated origin.
    void set_waterfall_live_factors(std::span<const float> live_factors,
                                    std::span<const float> landing_offsets = {});

    // per-frame WIND velocity (world-space; horizontal XZ carried in
    // x/z, y usually 0) sampled by the client from the  wind field / replicated
    // weather at the camera. Applied to particle motion scaled by each emitter's
    // wind_response so rain/snow SLANT in storms.  -- never hashed, and
    // this subsystem writes nothing back into sim/world_hash (one-way, regression review).
    void set_wind(const glm::vec3& wind_velocity) {
        m_wind_velocity = wind_velocity;
    }
    const glm::vec3& wind_velocity() const {
        return m_wind_velocity;
    }

    // Rebuilds the sim-deterministic emitter descriptor set for the supplied
    // world tick. rng_seed is derived from {world_seed, tick, emitter id}. This
    // is the ONLY surface snapshotted by the determinism gate.
    void rebuild_emitter_descriptors(uint64_t world_seed, uint64_t world_tick);
    const std::vector<EmitterDescriptor>& emitter_descriptors() const {
        return m_descriptors;
    }
    // FNV-1a hash of the descriptor set bytes (stable, order-preserving).
    uint64_t emitter_descriptor_hash() const;

    // Derives the deterministic per-emitter RNG seed from world state. PUBLIC so
    // the determinism gate can assert the derivation independently.
    static uint64_t
    derive_emitter_seed(uint64_t world_seed, uint64_t world_tick, uint32_t emitter_id);

    // The one blend state shared by every emitter in the instanced draw. The
    // fragment stage writes premultiplied colour and selects coverage through
    // u_alphaBlendBatch; ambient dust scales the float lit target behind it.
    static void apply_blend_state();

    // Advances  particle motion by dt and refills the persistent
    // mapping for this frame. Spawn counts use the deterministic per-emitter
    // seed so even the render-side spawn pattern is reproducible (it still never
    // feeds world_hash). A no-op (zero GL writes) when no emitters exist.
    void update(float dt);

    // Blends the live particles into the lighting HDR target. Reads the
    // G-buffer depth for soft-particle fade. No-op when no live particles.
    // reads its inputs (sun/ambient/point-lights/
    // G-buffer depth/lit-scene draw target) from the RenderContext seam instead
    // of RenderPipeline&. RETURNS the instances drawn (0 on a no-op) so the
    // pipeline owns the stat bump at the call site.
    // Shipping dispatch supplies known enable state; direct hosts preserve arbitrary state.
    std::size_t execute(const RenderContext& ctx, const Camera& camera, const CallerState& caller);
    std::size_t execute_external(const RenderContext& ctx, const Camera& camera);
    // Preserve the existing direct-call boundary for previews and pass consumers.
    std::size_t execute(const RenderContext& ctx, const Camera& camera) {
        return execute_external(ctx, camera);
    }

private:
    struct ActiveEmitter {
        EmitterData data;
        uint32_t id = 0;
        glm::vec3 world_origin{0.0f};
        uint64_t rng_seed = 0;
        double spawn_accumulator = 0.0; // fractional particles carried frame to frame
        uint64_t rng_state = 0;         // xorshift state, render-only
        float spawn_scale = 1.0f;       // live presentation intensity, not authored data
        float landing_offset_y = 0.0f;
        glm::vec3 spray_displacement{};
        float baked_intensity = 1.0f;
        float authored_rise = 0.0f;
        bool precip_may_have_particles = false;
        bool waterfall_spray = false;
        ParticleCategory category = ParticleCategory::Authored;
        AmbientScope ambient_scope = kEveryBiome;
        std::size_t waterfall_site = kInvalidEmitter;
        bool anchor_pool = false;  // owned by bind_effect_anchors
        bool anchor_bound = false; // `anchor` is live
        EffectAnchor anchor;
    };

    // Render-only particle (motion state lives here, NEVER snapshotted).
    struct Particle {
        glm::vec3 pos{0.0f};
        glm::vec3 prev_pos{0.0f};
        glm::vec3 vel{0.0f};
        float age = 0.0f;
        float lifetime = 1.0f;
        uint32_t emitter_index = 0;
        bool alive = false;
        bool has_prev_pos = false;
        ParticleCategory category = ParticleCategory::Authored;
        AmbientScope ambient_scope = kEveryBiome; // used by the ambient category
    };

    // Index of an idle pool emitter that now runs the anchor's file, or
    // kMaxEmitters.
    std::size_t acquire_anchor_emitter(const std::filesystem::path& root,
                                       const EffectAnchor& anchor);
    void spawn_from_emitter(ActiveEmitter& emitter, float dt);
    void retire_emitter_particles(uint32_t emitter_index);
    // Removes the live particles of every flagged emitter in one sweep of the ring.
    void retire_emitters_particles(const std::array<bool, kMaxEmitters>& retire);
    void retire_switched_precipitation();
    //  spawn a small splash burst at world_pos using the registered
    // splash template emitter (no-op when none registered). Render-only.
    void spawn_splash_burst(const glm::vec3& world_pos,
                            int count,
                            ActiveEmitter& splash_template,
                            ParticleCategory category);
    // Takes the slot of the next new particle, or kMaxInstances with a recorded
    // refusal of `remaining` particles when the category or the biome has no room.
    std::size_t claim_slot(ParticleCategory category,
                           uint32_t remaining,
                           AmbientScope ambient_scope = kEveryBiome);
    void release_slot(std::size_t slot);
    void append_effect_instances(InstanceRecord* records, HistoryRecord* history);
    void report_new_refusals();

    std::unique_ptr<Shader> m_shader;
    std::unique_ptr<Shader> m_geometry_shader;
    bool m_geometry_expansion = false;
    Rhi::ParticleBuffers m_buffers;
    RenderResourceRegistry m_external;
    std::size_t m_ring_cursor = 0;

    std::vector<ActiveEmitter> m_active_emitters;
    std::vector<EmitterDescriptor> m_descriptors;

    // Ring buffer of live particles (oldest evicted on overflow).
    struct ActiveSlots;
    std::unique_ptr<ActiveSlots> m_active_slots;
    std::vector<Particle> m_particles;
    std::size_t m_update_slot_visits = 0;
    std::size_t m_ring_head = 0; // next write slot
    std::size_t m_live_count = 0;

    ParticleQuotaTelemetry m_quota;
    std::array<bool, static_cast<std::size_t>(ParticleCategory::Count)> m_refusal_reported{};
    std::vector<EffectInstance> m_effect_instances;
    bool m_world_seeded = false;
    uint64_t m_world_seed = 0;

    // Per-frame instance count actually written to the mapping.
    std::size_t m_frame_instance_count = 0;
    uint32_t m_next_emitter_id = 0;
    std::size_t m_ambient_emitter_index = kMaxEmitters;
    std::array<uint32_t, 2> m_precip_emitters{kInvalidEmitter, kInvalidEmitter};
    std::array<bool, 2> m_precip_load_attempted{};
    std::filesystem::path m_precip_root;
    bool m_splash_load_attempted = false;
    ImpactSurface m_rain_ground;
    std::map<std::string, EmitterData> m_anchor_files; // not loaded = unreadable
    AnchorStats m_anchor_stats;
    bool m_anchor_refusal_reported = false;

    // per-frame wind velocity (render-only) + splash template index.
    glm::vec3 m_wind_velocity{0.0f};
    static constexpr std::size_t kNoSplashEmitter = static_cast<std::size_t>(-1);
    std::size_t m_splash_emitter_index = kNoSplashEmitter;

    // cached camera SCREEN basis from the previous
    // execute, used by update to orient rain streaks by the velocity PROJECTED
    // INTO SCREEN SPACE (right/up) rather than by raw world XY. Looking down a
    // falling drop projects to a near-zero screen vector, so the streak shrinks
    // toward a round droplet instead of painting a fake vertical veil/grey haze.
    // Render-only; never hashed (per-particle motion is not snapshotted, ).
    glm::vec3 m_view_right{1.0f, 0.0f, 0.0f};
    glm::vec3 m_view_up{0.0f, 1.0f, 0.0f};
    glm::vec3 m_view_forward{0.0f, 0.0f, -1.0f};
    bool m_have_view_basis = false;
};

} // namespace Luminumbra::Rendering
